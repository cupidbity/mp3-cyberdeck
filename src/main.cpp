// ESP32-S3-Touch-LCD-1.46B  MP3 player with a now-playing UI
//
// microSD (.mp3) -> ESP32-audioI2S -> PCM5101 DAC -> amp -> speaker, with the
// title/artist shown on the SPD2010 round display over a pixel-art skin.
//
// The display uses Waveshare's own esp_lcd SPD2010 driver (src/esp_lcd_spd2010.c)
// so the panel's full vendor init runs. The UI is drawn into an Adafruit
// GFXcanvas16 framebuffer in PSRAM and pushed to the panel.
//
// Bring-up order (pins/bits verified against Waveshare's schematic + driver):
//   1. I2C + TCA9554 expander   (LCD reset + SD "D3/mode" line)
//   2. LCD reset via expander, then the SPD2010 QSPI panel (esp_lcd)
//   3. microSD in SD_MMC 1-bit mode (D3 held high via expander)
//   4. PCM5101 I2S audio
//   5. A core-0 task keeps the panel refreshed while audio runs on core 1.

#include <Arduino.h>
#include <vector>
#include <Wire.h>
#include <FS.h>
#include <SD_MMC.h>
#include <ArduinoJson.h>
#include <Adafruit_GFX.h>
#include "Audio.h"                 // schreibfaul1/ESP32-audioI2S

#include "driver/spi_master.h"
#include "esp_lcd_panel_io.h"
#include "esp_lcd_panel_ops.h"
#include "esp_lcd_spd2010.h"       // Waveshare's esp_lcd panel driver (C, extern-C guarded)

#include "Touch_SPD2010.h"         // SPD2010 capacitive touch (I2C)
#include "ui_play.h"               // 412x412 RGB565 skin with the play (>) button
#include "ui_pause.h"              // 412x412 RGB565 skin with the pause (||) button
#include "rainyhearts14.h"         // imported font (rainyhearts.ttf) as a GFXfont

// Shared I2C bus
static const int PIN_I2C_SCL = 10;
static const int PIN_I2C_SDA = 11;

// SPD2010 display (QSPI)
static const int PIN_LCD_CS   = 21;
static const int PIN_LCD_SCK  = 40;
static const int PIN_LCD_SDA0 = 46;
static const int PIN_LCD_SDA1 = 45;
static const int PIN_LCD_SDA2 = 42;
static const int PIN_LCD_SDA3 = 41;
static const int PIN_LCD_TE   = 18;
static const int PIN_LCD_BL   = 5;     // backlight
static const int LCD_WIDTH    = 412;
static const int LCD_HEIGHT   = 412;
static const int LCD_STRIP    = 40;    // rows pushed per QSPI transfer

// microSD (SD_MMC, 1-bit)
static const int PIN_SD_CLK = 14;
static const int PIN_SD_CMD = 17;
static const int PIN_SD_D0  = 16;

// PCM5101 I2S audio
static const int PIN_I2S_DOUT = 47;
static const int PIN_I2S_BCLK = 48;
static const int PIN_I2S_LRC  = 38;

// Soft power latch (battery). This board's PWR button only gives a momentary
// power pulse; BAT_Control must be held HIGH or it powers off once released.
static const int PIN_PWR_CONTROL = 7;   // BAT_Control: drive HIGH to stay powered
static const int PIN_PWR_KEY     = 6;   // Key_BAT: PWR button, active low
static const int PIN_BAT_ADC     = 8;   // BAT_ADC: battery voltage sense (via /3 divider)
static const int PIN_BOOT_KEY    = 0;   // BOOT button, active low

// TCA9554 I/O expander. Waveshare's API numbers pins 1..8; register bit = pin-1.
static const uint8_t TCA9554_ADDR       = 0x20;
static const uint8_t TCA9554_REG_OUTPUT = 0x01;
static const uint8_t TCA9554_REG_CONFIG = 0x03;   // 0 = output, 1 = input

static const uint8_t EXIO_LCD_RESET = 2;   // EXIO2 -> LCD reset
// On the 1.46B board the SD "D3/mode" line is EXIO3 (schematic: SD_CS = Extend_IO3).
// The non-B Waveshare code uses EXIO4; that pin is IMU_INT2 on the B board.
static const uint8_t EXIO_SD_ENABLE = 3;   // EXIO3 -> SD D3/mode line (hold HIGH)

static uint8_t expanderOutputShadow = 0x00;

static void expanderWriteRegister(uint8_t reg, uint8_t value) {
  Wire.beginTransmission(TCA9554_ADDR);
  Wire.write(reg);
  Wire.write(value);
  Wire.endTransmission();
}

static void expanderSetPin(uint8_t pinNumber, bool high) {
  const uint8_t bit = pinNumber - 1;
  if (high) expanderOutputShadow |=  (1 << bit);
  else      expanderOutputShadow &= ~(1 << bit);
  expanderWriteRegister(TCA9554_REG_OUTPUT, expanderOutputShadow);
}

static void expanderBegin() {
  expanderWriteRegister(TCA9554_REG_CONFIG, 0x00);   // all pins = output
  expanderOutputShadow = 0x00;
  expanderWriteRegister(TCA9554_REG_OUTPUT, expanderOutputShadow);
}

// Exposed for the touch driver, which resets the touch controller via EXIO1.
void Set_EXIO(uint8_t pin, uint8_t state) {
  expanderSetPin(pin, state != 0);
}

static esp_lcd_panel_handle_t panelHandle = nullptr;
static GFXcanvas16 *canvas = nullptr;

// This SPD2010 reads pixels as big-endian RGB565, but GFXcanvas16 stores native
// little-endian, so colors are built as standard RGB565 and byte-swapped.
static inline uint16_t color565(uint8_t r, uint8_t g, uint8_t b) {
  uint16_t c = ((uint16_t)(r >> 3) << 11) | ((uint16_t)(g >> 2) << 5) | (uint16_t)(b >> 3);
  return (uint16_t)((c >> 8) | (c << 8));
}
static const uint16_t COLOR_BG     = 0x0000;                  // black
static const uint16_t COLOR_TITLE  = color565(0, 200, 220);   // cyan-ish (status text)
static const uint16_t COLOR_TRACK  = color565(255, 255, 255); // white (status text)
static const uint16_t COLOR_SONG   = color565(120, 70, 85);   // dark rose (title)
static const uint16_t COLOR_ARTIST = color565(175, 120, 135); // lighter rose (artist)

static bool lcdInit() {
  spi_bus_config_t busConfig = {};
  busConfig.sclk_io_num  = PIN_LCD_SCK;
  busConfig.data0_io_num = PIN_LCD_SDA0;
  busConfig.data1_io_num = PIN_LCD_SDA1;
  busConfig.data2_io_num = PIN_LCD_SDA2;
  busConfig.data3_io_num = PIN_LCD_SDA3;
  busConfig.data4_io_num = -1;
  busConfig.data5_io_num = -1;
  busConfig.data6_io_num = -1;
  busConfig.data7_io_num = -1;
  busConfig.max_transfer_sz = LCD_WIDTH * LCD_STRIP * 2;
  busConfig.flags = SPICOMMON_BUSFLAG_MASTER;
  if (spi_bus_initialize(SPI2_HOST, &busConfig, SPI_DMA_CH_AUTO) != ESP_OK) {
    Serial.println("[lcd] spi_bus_initialize failed");
    return false;
  }

  esp_lcd_panel_io_spi_config_t ioConfig = {};
  ioConfig.cs_gpio_num     = PIN_LCD_CS;
  ioConfig.dc_gpio_num     = -1;
  ioConfig.spi_mode        = 3;
  ioConfig.pclk_hz         = 40 * 1000 * 1000;
  ioConfig.trans_queue_depth = 10;
  ioConfig.lcd_cmd_bits    = 32;
  ioConfig.lcd_param_bits  = 8;
  ioConfig.flags.quad_mode = 1;
  esp_lcd_panel_io_handle_t ioHandle = nullptr;
  if (esp_lcd_new_panel_io_spi((esp_lcd_spi_bus_handle_t)SPI2_HOST, &ioConfig, &ioHandle) != ESP_OK) {
    Serial.println("[lcd] new_panel_io_spi failed");
    return false;
  }

  spd2010_vendor_config_t vendorConfig = {};
  vendorConfig.flags.use_qspi_interface = 1;
  esp_lcd_panel_dev_config_t panelConfig = {};
  panelConfig.reset_gpio_num = -1;                       // reset handled via expander
  panelConfig.rgb_ele_order  = LCD_RGB_ELEMENT_ORDER_RGB;
  panelConfig.data_endian    = LCD_RGB_DATA_ENDIAN_BIG;
  panelConfig.bits_per_pixel = 16;
  panelConfig.vendor_config  = &vendorConfig;
  if (esp_lcd_new_panel_spd2010(ioHandle, &panelConfig, &panelHandle) != ESP_OK) {
    Serial.println("[lcd] new_panel_spd2010 failed");
    return false;
  }
  esp_lcd_panel_reset(panelHandle);
  esp_lcd_panel_init(panelHandle);
  esp_lcd_panel_disp_on_off(panelHandle, true);

  canvas = new GFXcanvas16(LCD_WIDTH, LCD_HEIGHT);   // framebuffer in PSRAM
  if (!canvas || !canvas->getBuffer()) {
    Serial.println("[lcd] canvas alloc failed");
    return false;
  }
  canvas->setTextWrap(false);   // long titles/artists must stay on one line (they marquee)
  return true;
}

static void pushCanvas() {
  if (!panelHandle || !canvas) return;
  uint16_t *buffer = canvas->getBuffer();
  for (int y = 0; y < LCD_HEIGHT; y += LCD_STRIP) {
    int height = min(LCD_STRIP, LCD_HEIGHT - y);
    esp_lcd_panel_draw_bitmap(panelHandle, 0, y, LCD_WIDTH, y + height,
                              buffer + (size_t)y * LCD_WIDTH);
  }
}

static bool isPlaying = true;

static void showSkin(bool playing) {
  if (!canvas) return;
  memcpy(canvas->getBuffer(), playing ? ui_pause : ui_play,
         (size_t)LCD_WIDTH * LCD_HEIGHT * 2);
}

// Center of the play/pause button in the skin (display pixels) + tap radius.
static const int BUTTON_CX = 208;
static const int BUTTON_CY = 319;
static const int BUTTON_R  = 55;

static const int TITLE_BASELINE  = 138;
static const int ARTIST_BASELINE = 170;

static String songTitle  = "";
static String songArtist = "";

// Screen state. The core-1 loop only flips these flags; all framebuffer drawing
// happens on core 0 (the display task) so the two cores never fight over it.
static volatile bool screenDirty = false;
static uint16_t titleTextW = 0, artistTextW = 0;
static int titleScrollX = 0, artistScrollX = 0;
static bool titleScroll = false, artistScroll = false;
static const int MARQUEE_LIMIT = 280;   // scroll a line when it is wider than this (px)
static const int MARQUEE_SPEED = 2;     // px per frame

// Title/artist metadata loaded from /playlist.json on the SD card.
struct TrackMeta {
  String file;
  String title;
  String artist;
};
static std::vector<TrackMeta> metadata;

// Parse /playlist.json (an array of {file,title,artist,...}) into `metadata`.
static void loadMetadata() {
  metadata.clear();
  File jsonFile = SD_MMC.open("/playlist.json");
  if (!jsonFile) {
    Serial.println("[meta] no playlist.json (using filenames)");
    return;
  }
  JsonDocument doc;
  DeserializationError err = deserializeJson(doc, jsonFile);
  jsonFile.close();
  if (err) {
    Serial.printf("[meta] json parse error: %s\n", err.c_str());
    return;
  }
  for (JsonObject entry : doc.as<JsonArray>()) {
    TrackMeta meta;
    meta.file   = entry["file"].as<String>();
    meta.title  = entry["title"].as<String>();
    meta.artist = entry["artist"].as<String>();
    metadata.push_back(meta);
  }
  Serial.printf("[meta] %u entries from playlist.json\n", (unsigned)metadata.size());
}

// Fold common accented Latin letters (UTF-8) down to ASCII, since the bitmap
// font only has ASCII glyphs. e.g. "The Marias" instead of dropping the accent.
static String toAscii(const String &input) {
  String out;
  for (int i = 0; i < (int)input.length(); i++) {
    uint8_t c = (uint8_t)input[i];
    if (c < 0x80) {
      out += (char)c;
    } else if (c == 0xC3 && i + 1 < (int)input.length()) {
      uint8_t b = (uint8_t)input[++i];
      char a = 0;
      if      (b >= 0xA0 && b <= 0xA5) a = 'a';
      else if (b == 0xA7)              a = 'c';
      else if (b >= 0xA8 && b <= 0xAB) a = 'e';
      else if (b >= 0xAC && b <= 0xAF) a = 'i';
      else if (b == 0xB1)              a = 'n';
      else if (b >= 0xB2 && b <= 0xB6) a = 'o';
      else if (b >= 0xB9 && b <= 0xBC) a = 'u';
      else if (b >= 0x80 && b <= 0x85) a = 'A';
      else if (b == 0x87)              a = 'C';
      else if (b >= 0x88 && b <= 0x8B) a = 'E';
      else if (b >= 0x8C && b <= 0x8F) a = 'I';
      else if (b == 0x91)              a = 'N';
      else if (b >= 0x92 && b <= 0x96) a = 'O';
      else if (b >= 0x99 && b <= 0x9C) a = 'U';
      if (a) out += a;
    }
    // other multibyte sequences are dropped
  }
  return out;
}

// Resolve title/artist for a file: prefer playlist.json, then fall back to the
// "Title - Artist.mp3" filename convention.
static void parseTrack(const String &fileName) {
  String base = fileName;
  if (base.startsWith("/")) base = base.substring(1);

  const char *source = "filename";
  bool matched = false;
  for (const TrackMeta &meta : metadata) {
    if (meta.file == base) {
      songTitle  = toAscii(meta.title);
      songArtist = toAscii(meta.artist);
      matched = true;
      source = "json";
      break;
    }
  }

  if (!matched) {
    String name = base;
    int dot = name.lastIndexOf('.');
    if (dot > 0) name = name.substring(0, dot);
    int dash = name.indexOf(" - ");
    if (dash >= 0) {
      songTitle  = name.substring(0, dash);
      songArtist = name.substring(dash + 3);
    } else {
      songTitle  = name;
      songArtist = "";
    }
  }

  Serial.printf("[track] '%s' -> title='%s' artist='%s' (%s)\n",
                base.c_str(), songTitle.c_str(), songArtist.c_str(), source);
}

// Draw one line: centered if it fits, else a single-copy right-to-left scroll.
// Drawn twice (offset 1px) for a bolder stroke.
static void drawLine(const String &text, int baseline, uint16_t color,
                     uint16_t textW, bool scroll, int scrollX) {
  if (!text.length()) return;
  canvas->setTextColor(color);
  int x;
  if (scroll) {
    x = LCD_WIDTH - scrollX;               // enters from the right, exits left
  } else {
    int16_t boundX, boundY;
    uint16_t tw, th;
    canvas->getTextBounds(text, 0, 0, &boundX, &boundY, &tw, &th);
    x = (LCD_WIDTH - (int)tw) / 2 - boundX; // centered
  }
  canvas->setCursor(x, baseline);
  canvas->print(text);
  canvas->setCursor(x + 1, baseline);
  canvas->print(text);
}

// Measure both lines, decide which need scrolling, and reset scroll positions.
static void measureLines() {
  canvas->setFont(&rainyhearts14pt7b);
  int16_t boundX, boundY;
  uint16_t tw, th;
  canvas->getTextBounds(songTitle, 0, 0, &boundX, &boundY, &tw, &th);
  titleTextW = tw;  titleScroll  = (int)tw > MARQUEE_LIMIT;
  titleScrollX  = titleScroll ? (LCD_WIDTH + (int)tw) / 2 : 0;   // first frame centered
  canvas->getTextBounds(songArtist, 0, 0, &boundX, &boundY, &tw, &th);
  artistTextW = tw; artistScroll = (int)tw > MARQUEE_LIMIT;
  artistScrollX = artistScroll ? (LCD_WIDTH + (int)tw) / 2 : 0;
  canvas->setFont(nullptr);
}

// Render one full frame (skin + both lines) and advance any active scrolls. A
// full redraw each frame keeps the scrolling text residue-free.
static void renderFrame() {
  if (!canvas) return;
  showSkin(isPlaying);
  canvas->setFont(&rainyhearts14pt7b);
  drawLine(songTitle,  TITLE_BASELINE,  COLOR_SONG,   titleTextW,  titleScroll,  titleScrollX);
  drawLine(songArtist, ARTIST_BASELINE, COLOR_ARTIST, artistTextW, artistScroll, artistScrollX);
  canvas->setFont(nullptr);

  if (titleScroll) {
    int period = (int)titleTextW + LCD_WIDTH + 80;   // full travel + a blank gap
    titleScrollX += MARQUEE_SPEED;
    if (titleScrollX >= period) titleScrollX = 0;
  }
  if (artistScroll) {
    int period = (int)artistTextW + LCD_WIDTH + 80;
    artistScrollX += MARQUEE_SPEED;
    if (artistScrollX >= period) artistScrollX = 0;
  }
}

// The SPD2010 shimmers unless the framebuffer is re-pushed continuously, but
// doing that in loop() would starve the audio and make it scratchy. So the panel
// is refreshed here on core 0 while audio runs on core 1: separate peripherals
// (SPI2 vs I2S), so they never contend. This task also owns all canvas drawing.
static void displayRefreshTask(void *param) {
  const TickType_t period = pdMS_TO_TICKS(33);   // ~30 fps
  TickType_t lastWake = xTaskGetTickCount();
  for (;;) {
    if (screenDirty) { measureLines(); renderFrame(); screenDirty = false; }
    else if (titleScroll || artistScroll) { renderFrame(); }
    pushCanvas();
    vTaskDelayUntil(&lastWake, period);
  }
}

// Simple status screen (used before the first track / on errors).
static void drawStatus(const String &message) {
  if (!canvas) return;
  canvas->fillScreen(COLOR_BG);
  canvas->setFont(nullptr);
  canvas->setTextColor(COLOR_TITLE);
  canvas->setTextSize(4);
  canvas->setCursor(150, 70);
  canvas->print("MP3");
  canvas->setTextColor(COLOR_TRACK);
  canvas->setTextSize(2);
  canvas->setCursor(30, 210);
  canvas->print(message);
  pushCanvas();
}

// The SD "D3/mode" line is on the TCA9554 expander, but the board revision
// determines which pin: EXIO3 on the 1.46B schematic, EXIO4 in the non-B code.
// Try each; hold the line high only if the card actually mounts, otherwise a
// driven-high line with no card disturbs the display.
static const uint8_t SD_ENABLE_CANDIDATES[] = {3, 4};

static bool tryMountWith(uint8_t exioPin) {
  expanderSetPin(3, false);
  expanderSetPin(4, false);
  expanderSetPin(exioPin, true);             // SD mode (D3 high)
  delay(20);
  // 1-bit mode; never auto-format the card
  if (SD_MMC.begin("/sdcard", true, false)) return true;
  SD_MMC.end();
  return false;
}

static bool mountSdCard() {
  if (!SD_MMC.setPins(PIN_SD_CLK, PIN_SD_CMD, PIN_SD_D0, -1, -1, -1)) {
    Serial.println("[sd] setPins failed");
    return false;
  }
  for (uint8_t exioPin : SD_ENABLE_CANDIDATES) {
    if (tryMountWith(exioPin)) {
      Serial.printf("[sd] mounted via EXIO%u, %llu MB\n",
                    exioPin, SD_MMC.cardSize() / (1024ULL * 1024ULL));
      return true;
    }
    Serial.printf("[sd] EXIO%u: no card response\n", exioPin);
  }
  expanderSetPin(3, false);                   // release both to keep the display clean
  expanderSetPin(4, false);
  Serial.println("[sd] mount failed (is a FAT32 card fully seated in the slot?)");
  return false;
}

Audio   audioPlayer;
uint8_t currentVolume = 21;   // 0..21 (max)

static std::vector<String> playlist;
static int trackIndex = 0;

// Collect every .mp3 in the SD root into the playlist.
static void scanPlaylist() {
  loadMetadata();
  playlist.clear();
  File root = SD_MMC.open("/");
  for (File entry = root.openNextFile(); entry; entry = root.openNextFile()) {
    String name = entry.name();
    int slash = name.lastIndexOf('/');
    String baseName = (slash >= 0) ? name.substring(slash + 1) : name;
    if (baseName.startsWith(".")) continue;   // skip hidden / macOS "._" AppleDouble files
    if (!entry.isDirectory() && (baseName.endsWith(".mp3") || baseName.endsWith(".MP3"))) {
      playlist.push_back(name);
    }
  }
  Serial.printf("[playlist] %u tracks\n", (unsigned)playlist.size());
}

// Play a track by index (wraps around in both directions).
static void playTrackAt(int index) {
  if (playlist.empty()) { drawStatus("no mp3 found"); return; }
  int count = (int)playlist.size();
  trackIndex = ((index % count) + count) % count;
  String name = playlist[trackIndex];
  String fullPath = name.startsWith("/") ? name : ("/" + name);
  Serial.printf("[play] %d/%d %s\n", trackIndex + 1, count, fullPath.c_str());
  audioPlayer.connecttoFS(SD_MMC, fullPath.c_str());
  isPlaying = true;
  parseTrack(name);
  screenDirty = true;           // core-0 task draws the player screen
}

static void nextTrack() { playTrackAt(trackIndex + 1); }
static void prevTrack() { playTrackAt(trackIndex - 1); }

static void startFirstTrack() {
  scanPlaylist();
  playTrackAt(0);
}

// Long-press PWR: cut the battery latch to power off (on battery). On USB there
// is no latch to release, so just blank the screen and halt.
static void shutdown() {
  Serial.println("[power] shutting down");
  ledcWrite(PIN_LCD_BL, 0);
  digitalWrite(PIN_PWR_CONTROL, LOW);
  delay(200);
  while (true) { delay(1000); }
}

// BOOT button: re-mount the card and rebuild the playlist (e.g. after swapping
// the SD card or adding files), then start from the first track.
static void reloadSdCard() {
  Serial.println("[sd] reloading");
  SD_MMC.end();
  if (mountSdCard()) {
    scanPlaylist();
    playTrackAt(0);
  } else {
    drawStatus("SD error");
  }
}

void setup() {
  // Read the PWR button before anything else. Held at power-on means we booted
  // from battery (this board is press-to-boot), so latch battery power. On USB
  // the board auto-boots with the button up: leave BAT_Control completely
  // untouched there, because driving that pin at all perturbs the display rail
  // and washes out the colors.
  pinMode(PIN_PWR_KEY, INPUT_PULLUP);
  delay(120);
  bool onBattery = (digitalRead(PIN_PWR_KEY) == LOW);
  if (onBattery) {
    pinMode(PIN_PWR_CONTROL, OUTPUT);
    digitalWrite(PIN_PWR_CONTROL, HIGH);   // latch battery power on
  }

  Serial.begin(115200);
  delay(300);
  Serial.printf("\n[boot] ESP32-S3-Touch-LCD-1.46B MP3 player (%s)\n",
                onBattery ? "battery" : "USB");

  // I2C + expander first (the expander controls LCD reset and the SD mode line).
  Wire.begin(PIN_I2C_SDA, PIN_I2C_SCL, 400000);
  expanderBegin();

  // Reset the panel via the expander, then bring up the display.
  pinMode(PIN_LCD_TE, OUTPUT);
  expanderSetPin(EXIO_LCD_RESET, false);
  delay(50);
  expanderSetPin(EXIO_LCD_RESET, true);
  delay(50);

  if (!lcdInit()) {
    Serial.println("[lcd] init failed");
  }
  drawStatus("loading...");

  // Backlight PWM. USB and the battery rail need different levels to avoid
  // washout, chosen from the power source detected above.
  int backlightDuty = onBattery ? 410 : 560;
  ledcAttach(PIN_LCD_BL, 20000, 10);
  ledcWrite(PIN_LCD_BL, backlightDuty);
  Serial.printf("[power] source=%s backlight=%d\n",
                onBattery ? "battery" : "USB", backlightDuty);

  Touch_Init();                              // SPD2010 touch (shares the I2C bus)
  pinMode(PIN_BOOT_KEY, INPUT_PULLUP);       // BOOT button reloads the SD card

  if (!mountSdCard()) {
    drawStatus("SD error");
  }

  audioPlayer.setPinout(PIN_I2S_BCLK, PIN_I2S_LRC, PIN_I2S_DOUT);
  audioPlayer.setVolume(currentVolume);

  startFirstTrack();

  // Keep the panel refreshed on core 0 so audio can own core 1.
  xTaskCreatePinnedToCore(displayRefreshTask, "lcd_refresh", 4096, nullptr, 1, nullptr, 0);
}

// Gesture recognition: a horizontal swipe changes track, a tap on the center
// button toggles play/pause. We track the touch-down point and the last point
// seen while touching, then decide on release.
static const int SWIPE_MIN = 70;   // min horizontal travel to count as a swipe
static const int TAP_MAX   = 25;   // max travel to still count as a tap

static bool touchDown = false;
static int  touchStartX = 0, touchStartY = 0;
static int  touchLastX = 0, touchLastY = 0;

static void handleTouch() {
  uint16_t touchX = 0, touchY = 0;
  uint8_t  pointCount = 0;
  bool touching = Touch_Get_xy(&touchX, &touchY, nullptr, &pointCount, 1);

  if (touching && pointCount > 0) {
    if (!touchDown) {
      touchDown = true;
      touchStartX = touchX;
      touchStartY = touchY;
    }
    touchLastX = touchX;
    touchLastY = touchY;
    return;
  }

  if (!touchDown) return;            // nothing was in progress
  touchDown = false;                 // finger lifted -> classify the gesture

  int deltaX = touchLastX - touchStartX;
  int deltaY = touchLastY - touchStartY;
  int absX = abs(deltaX), absY = abs(deltaY);
  Serial.printf("[gesture] dx=%d dy=%d\n", deltaX, deltaY);

  if (absX >= SWIPE_MIN && absX > absY) {
    if (deltaX < 0) nextTrack();     // swipe left  -> next
    else            prevTrack();     // swipe right -> previous
  } else if (absX <= TAP_MAX && absY <= TAP_MAX) {
    int buttonDX = touchStartX - BUTTON_CX;
    int buttonDY = touchStartY - BUTTON_CY;
    if (buttonDX * buttonDX + buttonDY * buttonDY <= BUTTON_R * BUTTON_R) {
      audioPlayer.pauseResume();
      isPlaying = !isPlaying;
      screenDirty = true;
      Serial.printf("[play] %s\n", isPlaying ? "resumed" : "paused");
    }
  }
}

static void handleButtons() {
  // PWR held ~2s -> shutdown. Only arm this after the boot-time hold is released,
  // so booting on battery (which requires holding PWR) doesn't instantly power off.
  static bool pwrArmed = false;
  static uint32_t pwrPressStart = 0;
  bool pwrPressed = (digitalRead(PIN_PWR_KEY) == LOW);
  if (!pwrArmed) {
    if (!pwrPressed) pwrArmed = true;
  } else if (pwrPressed) {
    if (pwrPressStart == 0) pwrPressStart = millis();
    else if (millis() - pwrPressStart > 2000) shutdown();
  } else {
    pwrPressStart = 0;
  }

  // BOOT press -> reload the SD card / playlist.
  static bool bootWasPressed = false;
  bool bootPressed = (digitalRead(PIN_BOOT_KEY) == LOW);
  if (bootPressed && !bootWasPressed) reloadSdCard();
  bootWasPressed = bootPressed;
}

void loop() {
  audioPlayer.loop();     // feed the audio stream; the display refreshes on core 0

  static uint32_t lastPollMs = 0;
  uint32_t nowMs = millis();
  if (nowMs - lastPollMs >= 50) {   // poll touch + buttons ~20 Hz
    lastPollMs = nowMs;
    handleTouch();
    handleButtons();
  }
}

// ESP32-audioI2S callbacks (handy during bring-up)
void audio_info(const char *info)    { Serial.printf("[audio] %s\n", info); }
void audio_id3data(const char *info) { Serial.printf("[id3] %s\n", info); }
void audio_eof_mp3(const char *info) { Serial.printf("[eof] %s\n", info); }
