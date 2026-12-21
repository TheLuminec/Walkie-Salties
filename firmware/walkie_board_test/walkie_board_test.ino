/*
  walkie_board_test.ino - bring-up test for the Walkie-Salties "InnerBoard"
  (ESP32-S3-WROOM-1-N16R8, PCM1808 mic ADC, NS4168 speaker amp)

  Arduino IDE settings:
    Board             ESP32S3 Dev Module
    Flash Size        16MB (128Mb)
    Partition Scheme  16M Flash (3MB APP/9.9MB FATFS)
    PSRAM             OPI PSRAM
    USB CDC On Boot   Disabled        (the console runs through the CH340C)
    Upload Speed      460800 or lower if 921600 fails

  Serial console: 115200 baud. Type one letter:
    h  help            t  self-test (start here)
    l  red LEDs        r  RGB LED          b  button + volume pot, live
    s  speaker tone    m  mic level meter  e  echo: record 3 s, play it back
    w  WiFi scan       Any key stops a running test.

  If the upload doesn't start by itself: hold BOOT, tap RESET, release BOOT.

  Pins (from Netlist_PCB1_2026-11-11.tel):
    IO4 MCLK  IO5 BCLK  IO6 LRCLK  IO7 -> NS4168  IO15 <- PCM1808
    IO16 amp enable (HIGH = on)    IO17 WS2812    IO1 button (LOW = pressed)
    IO10 volume pot                IO45/48/47/21 LED2/LED3/LED4/LED5

  The mic is on the ADC's RIGHT channel. The NS4168 also plays the RIGHT channel
  (2.7 V on CTRL), but this sketch sends the same audio to both.
*/
#include <ESP_I2S.h>
#include <WiFi.h>
#include "dsp.h"

// ---------------- pins ----------------
const int PIN_MCLK = 4, PIN_BCLK = 5, PIN_LRCLK = 6, PIN_DOUT = 7, PIN_DIN = 15;
const int PIN_AMP = 16, PIN_RGB = 17, PIN_BUTTON = 1, PIN_POT = 10;
const int PIN_LEDS[4] = {45, 48, 47, 21};  // LED2, LED3, LED4, LED5

// ---------------- audio ----------------
const uint32_t RATE = 16000;  // the ADC needs MCLK = 256 x RATE and 64 bit clocks per frame
const size_t CHUNK = 240;     // frames per read/write, 15 ms
const double TEST_HZ = 1000;
const float TEST_LEVEL = 0.15f;      // speaker test level, fraction of full scale
const size_t CAPTURE = RATE / 2;     // 0.5 s per measurement
const int MIC = 1;                   // right channel

I2SClass i2s;
bool i2sOk = false;
int32_t *capBuf = nullptr;  // CAPTURE stereo frames, in PSRAM
int passed, failed;

// ---------------- helpers ----------------
bool keyPressed() {
  if (!Serial.available()) return false;
  while (Serial.available()) Serial.read();
  return true;
}

void ampOn(bool on) {
  digitalWrite(PIN_AMP, on ? HIGH : LOW);
  if (on) delay(50);
}

void rgb(uint8_t r, uint8_t g, uint8_t b) {
  // The WS2812D-F8 takes red first, unlike most WS2812s (seen on the built boards).
  rgbLedWriteOrdered(PIN_RGB, LED_COLOR_ORDER_RGB, r, g, b);
}

void check(const char *name, bool ok, const char *hint) {
  Serial.printf("  [%s] %s\n", ok ? "PASS" : "FAIL", name);
  if (!ok && hint[0]) Serial.printf("         -> %s\n", hint);
  if (ok) passed++;
  else failed++;
}

bool readFrames(int32_t *dst, size_t frames) {
  size_t want = frames * 2 * sizeof(int32_t), got = 0;
  uint32_t t0 = millis();
  while (got < want && millis() - t0 < 2000) {
    got += i2s.readBytes((char *)dst + got, want - got);
  }
  return got == want;
}

void writeTone(double hz, float level, double &phase) {
  static int32_t out[CHUNK * 2];
  for (size_t i = 0; i < CHUNK; i++) {
    int32_t v = (int32_t)(sin(phase) * level * 2147483000.0);
    phase += 2 * PI * hz / RATE;
    if (phase > 2 * PI) phase -= 2 * PI;
    out[2 * i] = out[2 * i + 1] = v;
  }
  i2s.write((const uint8_t *)out, sizeof(out));
}

// Records CAPTURE frames into capBuf, optionally with a tone on the speaker.
// The first 200 ms are thrown away: old DMA data and the speaker starting up.
bool capture(float toneLevel) {
  if (!i2sOk || !capBuf) return false;
  static int32_t junk[CHUNK * 2];
  double phase = 0;
  bool ok = true;
  for (size_t f = 0; f < RATE / 5 && ok; f += CHUNK) {
    if (toneLevel > 0) writeTone(TEST_HZ, toneLevel, phase);
    ok = readFrames(junk, CHUNK);
  }
  for (size_t f = 0; f < CAPTURE && ok; f += CHUNK) {
    if (toneLevel > 0) writeTone(TEST_HZ, toneLevel, phase);
    size_t n = min(CHUNK, CAPTURE - f);
    ok = readFrames(capBuf + 2 * f, n);
  }
  return ok;
}

const char *resetName(esp_reset_reason_t r) {
  switch (r) {
    case ESP_RST_POWERON: return "power on";
    case ESP_RST_EXT: return "reset pin";
    case ESP_RST_SW: return "software";
    case ESP_RST_PANIC: return "CRASH";
    case ESP_RST_BROWNOUT: return "BROWNOUT (3.3 V dipped)";
    case ESP_RST_INT_WDT:
    case ESP_RST_TASK_WDT:
    case ESP_RST_WDT: return "WATCHDOG";
    default: return "other";
  }
}

int scanWifi(int &best) {
  WiFi.mode(WIFI_STA);
  WiFi.disconnect();
  delay(100);
  int n = WiFi.scanNetworks();
  best = -999;
  for (int i = 0; i < n; i++) best = max(best, (int)WiFi.RSSI(i));
  return n;
}

void wifiOff() {
  WiFi.scanDelete();
  WiFi.mode(WIFI_OFF);
}

// ---------------- tests ----------------
void cmdSelfTest() {
  passed = failed = 0;
  Serial.println("\n=== Self-test ===");
  Serial.printf("  chip %s rev %d, last reset: %s\n", ESP.getChipModel(), ESP.getChipRevision(), resetName(esp_reset_reason()));

  check("No brownout at the last reset", esp_reset_reason() != ESP_RST_BROWNOUT, "Check U10, its caps, the USB cable and the charger.");
  check("16 MB flash", ESP.getFlashChipSize() == 16u * 1024 * 1024, "Set Flash Size to 16MB in the IDE.");
  check("8 MB PSRAM", ESP.getPsramSize() > 7u * 1024 * 1024, "Set PSRAM to OPI PSRAM in the IDE.");
  check("I2S started", i2sOk, "Firmware or settings problem, not soldering.");

  // Mic ADC, speaker silent
  ampOn(false);
  bool got = capture(0);
  check("I2S data read", got, "Firmware or settings problem, not soldering.");
  double quiet = 0, quietRms = 0;
  if (got) {
    Stats m = channelStats(capBuf, CAPTURE, MIC), l = channelStats(capBuf, CAPTURE, 0);
    quiet = toneAmplitude(capBuf, CAPTURE, MIC, TEST_HZ, RATE);
    quietRms = m.rms;
    Serial.printf("  mic channel  min %ld  max %ld  noise %.1f dBFS\n", (long)m.min, (long)m.max, toDb(m.rms));
    Serial.printf("  unused chan  min %ld  max %ld  noise %.1f dBFS\n", (long)l.min, (long)l.max, toDb(l.rms));
    check("PCM1808 sends live data", !m.stuck, "Measure U2 pin 3 (5 V, the VANA net) and pin 4 (3.3 V). Then check R5-R7 and U2's pins.");
    check("Mic input not clipping", m.max < 8300000 && m.min > -8300000, "Check the bias: VMID should be about 1.65 V. Then U3, R31, R32.");
  }

  // Speaker to mic, through the air
  if (got) {
    ampOn(true);
    bool ok = capture(TEST_LEVEL);
    ampOn(false);
    double loud = ok ? toneAmplitude(capBuf, CAPTURE, MIC, TEST_HZ, RATE) : 0;
    Serial.printf("  1 kHz at the mic: %.1f dBFS with the speaker off, %.1f dBFS on\n", toDb(quiet), toDb(loud));
    // Above the silent tone level, the overall room noise, and a fixed floor of -80 dBFS
    check("Mic hears the speaker", loud > 4 * quiet && loud > 0.1 * quietRms && loud > 1e-4, "Needs a speaker on U6. If you heard the beep, suspect the mic side (m). If not, the amp side (s).");
  }

  int best;
  int n = scanWifi(best);
  wifiOff();
  if (n > 0) Serial.printf("  %d networks, strongest %d dBm\n", n, best);
  check("WiFi sees a network", n > 0, "Is there a 2.4 GHz network nearby? Then check U1's 3.3 V.");

  Serial.printf("=== %d passed, %d failed ===\n", passed, failed);
  Serial.println("Still to check by eye: l (LEDs), r (RGB), b (button + pot), e (echo).");
}

void cmdLeds() {
  Serial.println("Red LEDs: LED2, LED3, LED4, LED5 in turn, 3 rounds.");
  for (int round = 0; round < 3; round++) {
    for (int i = 0; i < 4; i++) {
      digitalWrite(PIN_LEDS[i], HIGH);
      delay(300);
      digitalWrite(PIN_LEDS[i], LOW);
      if (keyPressed()) return;
    }
  }
}

void cmdRgb() {
  const char *names[] = {"red", "green", "blue", "white (dim)"};
  const uint8_t c[4][3] = {{60, 0, 0}, {0, 60, 0}, {0, 0, 60}, {25, 25, 25}};
  for (int i = 0; i < 4; i++) {
    Serial.printf("RGB LED should be: %s\n", names[i]);
    rgb(c[i][0], c[i][1], c[i][2]);
    delay(1200);
    if (keyPressed()) break;
  }
  rgb(0, 0, 0);
}

void cmdInputs() {
  Serial.println("Press the button and turn the pot. Any key stops (30 s limit).");
  uint32_t t0 = millis();
  while (millis() - t0 < 30000 && !keyPressed()) {
    bool down = digitalRead(PIN_BUTTON) == LOW;
    int mv = analogReadMilliVolts(PIN_POT);
    digitalWrite(PIN_LEDS[0], down);
    Serial.printf("button %-8s  pot %4d mV\n", down ? "PRESSED" : "released", mv);
    delay(250);
  }
  digitalWrite(PIN_LEDS[0], LOW);
}

void cmdTone() {
  if (!i2sOk) return (void)Serial.println("I2S is not running.");
  Serial.println("1 kHz tone, 2 s quiet then 2 s louder.");
  ampOn(true);
  double phase = 0;
  for (size_t f = 0; f < RATE * 4 && !keyPressed(); f += CHUNK) {
    writeTone(TEST_HZ, f < RATE * 2 ? 0.05f : TEST_LEVEL, phase);
  }
  delay(100);
  ampOn(false);
  Serial.println("No sound: check the speaker, +5V at U4 pin 6, and CTRL (U4 pin 1), about 2.7 V while it plays.");
  Serial.println("Crackling or dropouts: the NS4168 wants 3.5 V logic on a 5 V supply and the ESP32 gives 3.3 V.");
  Serial.println("A silicon diode in series with U4 pin 6 lowers its supply enough to fix that.");
}

void cmdMeter() {
  if (!i2sOk) return (void)Serial.println("I2S is not running.");
  Serial.println("Talk into the mic. Any key stops (30 s limit).");
  static int32_t buf[CHUNK * 8 * 2];  // 120 ms
  ampOn(false);
  uint32_t t0 = millis();
  while (millis() - t0 < 30000 && !keyPressed()) {
    if (!readFrames(buf, CHUNK * 8)) return (void)Serial.println("No I2S data.");
    Stats s = channelStats(buf, CHUNK * 8, MIC);
    double db = toDb(s.rms);
    int bars = constrain((int)((db + 80) / 2), 0, 40);
    char bar[41];
    memset(bar, '#', bars);
    bar[bars] = 0;
    Serial.printf("%6.1f dBFS %s%s\n", db, bar, s.stuck ? "  STUCK: no live ADC data" : "");
  }
}

void cmdEcho() {
  if (!i2sOk) return (void)Serial.println("I2S is not running.");
  const size_t total = RATE * 3 / CHUNK * CHUNK;
  int16_t *rec = (int16_t *)ps_malloc(total * sizeof(int16_t));
  if (!rec) return (void)Serial.println("No PSRAM: set PSRAM to OPI PSRAM in the IDE.");
  static int32_t buf[CHUNK * 2];
  ampOn(false);
  for (int i = 0; i < 8; i++) readFrames(buf, CHUNK);  // drop old data

  Serial.println("Recording 3 s: talk now...");
  digitalWrite(PIN_LEDS[0], HIGH);
  int peak = 1;
  bool ok = true;
  for (size_t f = 0; f < total && ok; f += CHUNK) {
    ok = readFrames(buf, CHUNK);
    for (size_t i = 0; i < CHUNK; i++) {
      int v = sample24(buf, i, MIC) >> 8;
      rec[f + i] = v;
      peak = max(peak, abs(v));
    }
  }
  digitalWrite(PIN_LEDS[0], LOW);

  if (ok) {
    // Bring the loudest part to half scale (at most x32), then apply the volume pot.
    float gain = min(32.0f, 16000.0f / peak);
    Serial.printf("Playing (peak %d, gain x%.1f). The pot sets the volume.\n", peak, gain);
    ampOn(true);
    for (size_t f = 0; f < total && !keyPressed(); f += CHUNK) {
      float vol = constrain(analogReadMilliVolts(PIN_POT) / 3100.0f, 0.0f, 1.0f);
      for (size_t i = 0; i < CHUNK; i++) {
        int32_t v = (int32_t)(rec[f + i] * gain * vol) * 65536;
        buf[2 * i] = buf[2 * i + 1] = v;
      }
      i2s.write((const uint8_t *)buf, sizeof(buf));
    }
    delay(100);
    ampOn(false);
  } else {
    Serial.println("No I2S data.");
  }
  free(rec);
}

void cmdWifi() {
  Serial.println("Scanning...");
  int best;
  int n = scanWifi(best);
  for (int i = 0; i < n; i++) Serial.printf("  %4d dBm  ch %2d  %s\n", (int)WiFi.RSSI(i), (int)WiFi.channel(i), WiFi.SSID(i).c_str());
  Serial.printf("%d networks\n", n < 0 ? 0 : n);
  wifiOff();
}

void help() {
  Serial.println("\nWalkie-Salties board test");
  Serial.println("  t self-test   l LEDs   r RGB   b button+pot   s speaker tone");
  Serial.println("  m mic meter   e echo (record + play)   w WiFi scan   h help");
}

// ---------------- main ----------------
void setup() {
  pinMode(PIN_AMP, OUTPUT);
  digitalWrite(PIN_AMP, LOW);
  for (int p : PIN_LEDS) {
    pinMode(p, OUTPUT);
    digitalWrite(p, LOW);
  }
  pinMode(PIN_BUTTON, INPUT);  // R27 is the pull-up
  Serial.begin(115200);
  delay(300);
  rgb(0, 0, 0);

  i2s.setPins(PIN_BCLK, PIN_LRCLK, PIN_DOUT, PIN_DIN, PIN_MCLK);
  i2sOk = i2s.begin(I2S_MODE_STD, RATE, I2S_DATA_BIT_WIDTH_32BIT, I2S_SLOT_MODE_STEREO);
  capBuf = (int32_t *)ps_malloc(CAPTURE * 2 * sizeof(int32_t));
  if (!capBuf) capBuf = (int32_t *)malloc(CAPTURE * 2 * sizeof(int32_t));
  delay(700);  // the PCM1808 outputs zeros for 8960 samples (560 ms) after its clocks start

  help();
}

void loop() {
  if (!Serial.available()) return;
  char c = Serial.read();
  delay(5);
  while (Serial.available()) Serial.read();  // drop the line ending
  switch (c) {
    case 't': cmdSelfTest(); break;
    case 'l': cmdLeds(); break;
    case 'r': cmdRgb(); break;
    case 'b': cmdInputs(); break;
    case 's': cmdTone(); break;
    case 'm': cmdMeter(); break;
    case 'e': cmdEcho(); break;
    case 'w': cmdWifi(); break;
    case 'h': help(); break;
    default: return;
  }
  Serial.println("\nready (h = help)");
}
