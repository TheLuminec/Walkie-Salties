/*
  walkie.ino - firmware for the Walkie-Salties boards (ESP32-S3-WROOM-1-N16R8)

  Connects to WiFi and then to the relay server. Hold (or click) the button to talk.

  Arduino IDE settings:
    Board             ESP32S3 Dev Module
    Flash Size        16MB (128Mb)
    Partition Scheme  16M Flash (3MB APP/9.9MB FATFS)
    PSRAM             OPI PSRAM
    USB CDC On Boot   Disabled        (the console runs through the CH340C)
  Library: ArduinoJson 7 (Library Manager).

  First-time setup, in the serial monitor at 115200 baud with line ending "Newline":
    wifi add     asks for a network name and password (up to 5 networks)
    token        asks for this walkie's token, from `walkie-devices add` on the server
    restart
  Type help for the rest. The settings are stored on the board, so every board runs this same
  sketch, and no password or token is ever in the code.

  RGB LED:
    purple, blinking   needs setup (WiFi or token missing)
    blue, blinking     connecting to WiFi
    cyan, blinking     connecting to the relay
    red, fast blinks   the relay refused the token
    dim orange         ready
    yellow             asking to talk
    red                you are on the air
    green              someone else is talking
    purple             button is down but not in use: release it and press again
  Red LEDs 2-5: the other four walkies. On = online, blinking = talking.
*/
#include <ArduinoJson.h>
#include <ESP_I2S.h>
#include <NetworkClientSecure.h>
#include <Preferences.h>
#include <WiFi.h>
#include <WiFiMulti.h>
#include <lwip/sockets.h>
#include <atomic>
#include <mutex>
#include "adpcm.h"
#include "playback.h"
#include "session.h"
#include "websocket.h"

const char *VERSION = "0.1.0";
const char *DEFAULT_URL = "wss://walkie.calebturner.dev/ws";

// ---------------- pins ----------------
const int PIN_MCLK = 4, PIN_BCLK = 5, PIN_LRCLK = 6, PIN_DOUT = 7, PIN_DIN = 15;
const int PIN_AMP = 16, PIN_RGB = 17, PIN_BUTTON = 1, PIN_POT = 10;
const int PIN_LEDS[4] = {45, 48, 47, 21};  // LED2, LED3, LED4, LED5

// ---------------- audio ----------------
const size_t BLOCK = 160;             // samples handled at a time, 10 ms
const float DEFAULT_GAIN = 4.0f;      // microphone gain; change with the "gain" command
const float MAX_VOLUME = 0.6f;        // full volume can draw more than a USB port gives
const uint32_t AMP_HANG_MS = 300;     // the I2S driver holds up to 90 ms of sound
const int SEND_QUEUE_FRAMES = 25;     // 1 s

// ---------------- shared between the tasks ----------------
enum class Status { Setup, Wifi, Relay, Refused, Ready };
std::atomic<Status> status{Status::Setup};
std::atomic<Session::Talk> talkState{Session::Talk::Idle};
std::atomic<uint8_t> onlineLeds{0}, talkingLeds{0};  // bit 0 = LED2
std::atomic<bool> someoneTalking{false};
std::atomic<bool> buttonDown{false};
std::atomic<bool> capturing{false};  // the audio task fills sendQueue while this is set
std::atomic<float> micGain{DEFAULT_GAIN}, volume{0};
std::atomic<int> micPeak{0};

I2SClass i2s;
Playback playback;
std::mutex playbackLock;
QueueHandle_t sendQueue;  // encoded frames, FRAME_BYTES each

// ---------------- settings ----------------
const int MAX_NETWORKS = 5;
Preferences prefs;
WiFiMulti wifiMulti;
String token;  // read at start-up, then never changed, so the network task can use it freely
RelayUrl relayUrl;
int networkCount = 0;

String networkKey(const char *what, int i) {
  return String(what) + i;
}

void loadSettings() {
  prefs.begin("walkie");
  token = prefs.getString("token", "");
  micGain = prefs.getFloat("gain", DEFAULT_GAIN);
  String url = prefs.getString("url", DEFAULT_URL);
  if (!parseRelayUrl(url.c_str(), relayUrl)) parseRelayUrl(DEFAULT_URL, relayUrl);
  for (int i = 0; i < MAX_NETWORKS; i++) {
    String ssid = prefs.getString(networkKey("ssid", i).c_str(), "");
    if (ssid.isEmpty()) continue;
    String password = prefs.getString(networkKey("pass", i).c_str(), "");
    wifiMulti.addAP(ssid.c_str(), password.isEmpty() ? nullptr : password.c_str());
    networkCount++;
  }
}

// ---------------- network task ----------------
// The network connection as websocket.h wants it. Works for plain and TLS connections.
class NetLink {
public:
  NetworkClient *client = nullptr;
  int read(uint8_t *buf, size_t n) {
    int waiting = client->available();
    if (waiting > 0) return client->read(buf, min(n, (size_t)waiting));
    return client->connected() ? 0 : -1;
  }
  bool write(const uint8_t *buf, size_t n) {
    return client->write(buf, n) == n;
  }
  uint32_t now() {
    return millis();
  }
  void wait() {
    delay(2);
  }
  uint32_t random() {
    return esp_random();
  }
};

NetLink netLink;
WebSocket<NetLink> ws(netLink);
Session session;

// Copies what the LEDs and the audio task need to know.
void publishSession() {
  uint8_t online = 0, talking = 0;
  for (size_t i = 0; i < session.peers().size() && i < 4; i++) {
    const Peer &p = session.peers()[i];
    if (p.online) online |= 1 << i;
    if (p.id == session.speaker()) talking |= 1 << i;
  }
  onlineLeds = online;
  talkingLeds = talking;
  someoneTalking = !session.speaker().empty();
  Session::Talk talk = session.talk();
  if (talk != talkState) {
    if (talk == Session::Talk::Talking) Serial.println("On the air.");
    if (talkState == Session::Talk::Talking) Serial.printf("Off the air. Loudest moment: %d%% of full scale.\n", micPeak * 100 / 32768);
    if (talk == Session::Talk::Blocked) Serial.println("Can't talk now. Release the button and press it again.");
    talkState = talk;
  }
  capturing = talk == Session::Talk::Requested || talk == Session::Talk::Talking;
}

void waitOffline(uint32_t ms) {
  for (uint32_t start = millis(); millis() - start < ms; delay(10)) {
    session.setButton(buttonDown);
    publishSession();
  }
}

void sendQueuedFrames() {
  static uint8_t frame[FRAME_BYTES];
  while (xQueueReceive(sendQueue, frame, 0) == pdTRUE) {
    if (!ws.sendBinary(frame, sizeof(frame))) return;
  }
}

void onRelayAudio(const uint8_t *frame, size_t size) {
  static int16_t pcm[FRAME_SAMPLES];
  if (session.speaker().empty() || !decodeFrame(frame, size, pcm)) return;
  std::lock_guard<std::mutex> lock(playbackLock);
  playback.push(pcm, FRAME_SAMPLES);
}

// Talks to the relay until the connection ends. Returns true if it got as far as the welcome.
bool talkToRelay() {
  bool wasWelcomed = false;
  uint32_t opened = millis();
  while (ws.poll([](const char *t, size_t n) { session.onText(t, n); }, onRelayAudio)) {
    if (session.welcomed() && !wasWelcomed) {
      wasWelcomed = true;
      status = Status::Ready;
      Serial.printf("Connected to the relay as %s (%s).\n", session.name().c_str(), session.id().c_str());
    }
    if (!wasWelcomed && millis() - opened > 10000) break;
    if (WiFi.status() != WL_CONNECTED) break;

    bool down = buttonDown;
    if (!down && session.talk() == Session::Talk::Talking) sendQueuedFrames();  // the end of the sentence
    if (down && session.talk() == Session::Talk::Idle) {
      xQueueReset(sendQueue);  // nothing left over from last time
      micPeak = 0;
    }
    session.setButton(down);
    publishSession();
    if (session.talk() == Session::Talk::Talking) sendQueuedFrames();
    delay(5);
  }
  return wasWelcomed;
}

// One connection, from opening to closing. Returns true if it worked for a while.
bool connectToRelay() {
  const int TIMEOUT_MS = 8000;
  NetworkClient plain;
  NetworkClientSecure secure;
  int fd;
  if (relayUrl.tls) {
    secure.useBuiltinCACertBundle();
    secure.setHandshakeTimeout(15);
    if (!secure.connect(relayUrl.host.c_str(), relayUrl.port, TIMEOUT_MS)) return false;
    netLink.client = &secure;
    fd = secure.fd();
  } else {
    if (!plain.connect(relayUrl.host.c_str(), relayUrl.port, TIMEOUT_MS)) return false;
    netLink.client = &plain;
    fd = plain.fd();
  }
  int on = 1;  // send each audio frame at once instead of collecting them
  setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &on, sizeof(on));

  session.setButton(buttonDown);
  session.reset();
  int answer = ws.handshake(relayUrl, token.c_str(), TIMEOUT_MS);
  bool worked = answer == 101 && talkToRelay();
  netLink.client->stop();
  session.reset();
  publishSession();

  if (answer == 401) {
    Serial.println("The relay refused this walkie's token. Set it again with: token");
    status = Status::Refused;
    waitOffline(30000);
  } else if (answer != 101) {
    Serial.printf("The relay isn't available (answer %d).\n", answer);
  } else if (ws.closeCode() == 4000) {
    Serial.println("Another walkie is using this token. Trying again in 30 s.");
    waitOffline(30000);
  } else {
    Serial.printf("Lost the relay (code %d).\n", ws.closeCode());
  }
  return worked;
}

void networkTask(void *) {
  session.send = [](const char *text) { ws.sendText(text); };
  session.speakerStarted = [] {
    Serial.printf("%s is talking.\n", session.speaker().c_str());
    std::lock_guard<std::mutex> lock(playbackLock);
    playback.begin();
  };
  session.speakerStopped = [] {
    std::lock_guard<std::mutex> lock(playbackLock);
    playback.end();
  };

  if (networkCount == 0 || token.isEmpty()) {
    status = Status::Setup;
    for (;;) waitOffline(1000);
  }
  WiFi.mode(WIFI_STA);
  WiFi.setSleep(false);  // power saving adds delay and jitter

  uint32_t backoff = 1000;
  for (;;) {
    if (WiFi.status() != WL_CONNECTED) {
      status = Status::Wifi;
      if (wifiMulti.run(8000) != WL_CONNECTED) {
        waitOffline(1000);
        continue;
      }
      Serial.printf("WiFi: %s, %d dBm\n", WiFi.SSID().c_str(), (int)WiFi.RSSI());
      backoff = 1000;
    }
    status = Status::Relay;
    if (connectToRelay()) backoff = 1000;
    status = WiFi.status() == WL_CONNECTED ? Status::Relay : Status::Wifi;
    waitOffline(backoff * 3 / 4 + esp_random() % (backoff / 2));  // random, so the walkies don't all retry at once
    backoff = min(backoff * 2, (uint32_t)30000);
  }
}

// ---------------- audio task ----------------
// The microphone sets the pace: 10 ms in, 10 ms out, forever.
void audioTask(void *) {
  static int32_t io[BLOCK * 2];  // left, right, left, right...
  static int16_t mic[FRAME_SAMPLES], out[BLOCK];
  static uint8_t frame[FRAME_BYTES];
  AdpcmState encoder;
  size_t have = 0;
  uint16_t sequence = 0;
  uint32_t lastSound = 0;
  bool ampOn = false;

  for (;;) {
    if (i2s.readBytes((char *)io, sizeof(io)) != sizeof(io)) {
      delay(10);
      continue;
    }
    bool talking = capturing;
    if (talking) {
      float gain = micGain;
      int peak = micPeak;
      for (size_t i = 0; i < BLOCK; i++) {
        float v = io[2 * i + 1] / 65536.0f * gain;  // the microphone is on the right channel
        int16_t s = (int16_t)constrain(v, -32768.0f, 32767.0f);
        mic[have++] = s;
        peak = max(peak, abs((int)s));
      }
      micPeak = peak;
      if (have == FRAME_SAMPLES) {
        encodeFrame(encoder, sequence++, mic, frame);
        if (xQueueSend(sendQueue, frame, 0) != pdTRUE) {
          static uint8_t oldest[FRAME_BYTES];  // the network is behind: keep the newest second
          xQueueReceive(sendQueue, oldest, 0);
          xQueueSend(sendQueue, frame, 0);
        }
        have = 0;
      }
    } else {
      have = 0;
    }

    bool sound;
    {
      std::lock_guard<std::mutex> lock(playbackLock);
      sound = playback.pop(out, BLOCK);
    }
    if (talking) sound = false;  // the microphone would pick it up
    if (sound) {
      lastSound = millis();
      if (!ampOn) digitalWrite(PIN_AMP, HIGH);
      ampOn = true;
    } else if (ampOn && (talking || millis() - lastSound > AMP_HANG_MS)) {
      digitalWrite(PIN_AMP, LOW);
      ampOn = false;
    }
    float level = volume;
    for (size_t i = 0; i < BLOCK; i++) {
      int32_t v = sound ? (int32_t)(out[i] * level * 65536.0f) : 0;
      io[2 * i] = io[2 * i + 1] = v;  // the amplifier plays the right channel
    }
    i2s.write((const uint8_t *)io, sizeof(io));
  }
}

// ---------------- button, volume and LEDs ----------------
void setRgb(uint8_t r, uint8_t g, uint8_t b) {
  static uint32_t shown = 0xFFFFFFFF;
  uint32_t color = r << 16 | g << 8 | b;
  if (color == shown) return;
  shown = color;
  // The WS2812D-F8 takes red first, unlike most WS2812s (seen on the built boards).
  rgbLedWriteOrdered(PIN_RGB, LED_COLOR_ORDER_RGB, r, g, b);
}

void showStatus() {
  uint32_t now = millis();
  bool slow = now / 500 % 2, fast = now / 120 % 2;
  Session::Talk talk = talkState;
  switch (status.load()) {
    case Status::Setup: setRgb(slow ? 40 : 0, 0, slow ? 40 : 0); break;
    case Status::Wifi: setRgb(0, 0, slow ? 50 : 0); break;
    case Status::Relay: setRgb(0, slow ? 30 : 0, slow ? 30 : 0); break;
    case Status::Refused: setRgb(fast ? 60 : 0, 0, 0); break;
    case Status::Ready:
      if (talk == Session::Talk::Talking) setRgb(80, 0, 0);
      else if (talk == Session::Talk::Requested) setRgb(50, 35, 0);
      else if (someoneTalking) setRgb(0, 60, 0);
      else if (talk == Session::Talk::Blocked) setRgb(40, 0, 40);
      else setRgb(20, 6, 1);
      break;
  }
  uint8_t online = onlineLeds, talking = talkingLeds;
  for (int i = 0; i < 4; i++) {
    bool on = (online >> i & 1) && (!(talking >> i & 1) || fast);
    digitalWrite(PIN_LEDS[i], on);
  }
}

void readControls() {
  static bool last = false;
  static uint32_t changed = 0;
  bool down = digitalRead(PIN_BUTTON) == LOW;
  if (down != last) {
    last = down;
    changed = millis();
  } else if (millis() - changed >= 30) {
    buttonDown = down;
  }
  static uint32_t lastPot = 0;
  if (millis() - lastPot >= 50) {
    lastPot = millis();
    float turn = constrain(analogReadMilliVolts(PIN_POT) / 3100.0f, 0.0f, 1.0f);
    volume = 0.8f * volume + 0.2f * turn * turn * MAX_VOLUME;  // squared, because ears aren't linear
  }
}

void runPanel() {
  readControls();
  showStatus();
  delay(5);
}

// ---------------- serial console ----------------
String readLine() {
  String line;
  for (;;) {
    while (Serial.available()) {
      char c = Serial.read();
      if (c == '\n') {
        if (line.endsWith("\r")) line.remove(line.length() - 1);
        return line;
      }
      if (line.length() < 200) line += c;
    }
    runPanel();
  }
}

String ask(const char *question) {
  Serial.println(question);
  return readLine();
}

void cmdWifiAdd() {
  for (int i = 0; i < MAX_NETWORKS; i++) {
    if (!prefs.getString(networkKey("ssid", i).c_str(), "").isEmpty()) continue;
    String ssid = ask("Network name (empty to cancel):");
    if (ssid.isEmpty()) return;
    String password = ask("Password (empty for an open network):");
    if (ssid.length() > 32 || password.length() > 63 || (password.length() > 0 && password.length() < 8)) {
      Serial.println("Not saved: a name has up to 32 characters and a password 8 to 63.");
      return;
    }
    prefs.putString(networkKey("pass", i).c_str(), password);
    prefs.putString(networkKey("ssid", i).c_str(), ssid);
    Serial.printf("Saved \"%s\". Type restart to use it.\n", ssid.c_str());
    return;
  }
  Serial.println("All 5 places are used. Clear them with: wifi clear");
}

void cmdWifiClear() {
  for (int i = 0; i < MAX_NETWORKS; i++) {
    prefs.remove(networkKey("ssid", i).c_str());
    prefs.remove(networkKey("pass", i).c_str());
  }
  Serial.println("All networks removed. Type restart to apply.");
}

void cmdToken() {
  String entered = ask("Token (empty to cancel):");
  entered.trim();
  if (entered.isEmpty()) return;
  for (char c : entered) {
    if (!isalnum(c) && c != '-' && c != '_') {
      Serial.println("Not saved: that doesn't look like a token.");
      return;
    }
  }
  prefs.putString("token", entered);
  Serial.println("Saved. Type restart to use it.");
}

void cmdServer(String url) {
  RelayUrl parsed;
  url.trim();
  if (url == "default") url = DEFAULT_URL;
  if (!parseRelayUrl(url.c_str(), parsed)) {
    Serial.println("Use: server wss://host/ws   or   server ws://192.168.1.5:8002/ws   or   server default");
    return;
  }
  prefs.putString("url", url);
  Serial.printf("Saved %s. Type restart to use it.\n", url.c_str());
  if (!parsed.tls) Serial.println("This address is not encrypted. Only use it on your own network.");
}

void cmdGain(const String &text) {
  float gain = text.toFloat();
  if (gain < 0.1f || gain > 100) {
    Serial.println("Use a number from 0.1 to 100, for example: gain 6");
    return;
  }
  micGain = gain;
  prefs.putFloat("gain", gain);
  Serial.printf("Microphone gain is now %.1f.\n", gain);
}

void cmdStatus() {
  const char *names[] = {"needs setup", "connecting to WiFi", "connecting to the relay", "token refused", "ready"};
  Serial.printf("Walkie firmware %s: %s\n", VERSION, names[(int)status.load()]);
  Serial.printf("  relay     %s://%s:%u%s\n", relayUrl.tls ? "wss" : "ws", relayUrl.host.c_str(), relayUrl.port, relayUrl.path.c_str());
  Serial.printf("  token     %s\n", token.isEmpty() ? "missing" : "set");
  for (int i = 0; i < MAX_NETWORKS; i++) {
    String ssid = prefs.getString(networkKey("ssid", i).c_str(), "");
    if (!ssid.isEmpty()) Serial.printf("  network   %s\n", ssid.c_str());
  }
  if (WiFi.status() == WL_CONNECTED) Serial.printf("  WiFi      %s, %d dBm, %s\n", WiFi.SSID().c_str(), (int)WiFi.RSSI(), WiFi.localIP().toString().c_str());
  Serial.printf("  mic gain  %.1f\n", micGain.load());
  Serial.printf("  volume    %d%%\n", (int)(volume / MAX_VOLUME * 100));
  Serial.printf("  button    %s\n", buttonDown ? "down" : "up");
  Serial.printf("  memory    %u bytes free, lowest %u\n", (unsigned)ESP.getFreeHeap(), (unsigned)ESP.getMinFreeHeap());
}

void cmdHelp() {
  Serial.println("Commands:");
  Serial.println("  status        what the walkie is doing");
  Serial.println("  wifi add      add a WiFi network       wifi clear   remove all networks");
  Serial.println("  token         set this walkie's token");
  Serial.println("  server <url>  use another relay        server default");
  Serial.println("  gain <n>      microphone gain, normally 4");
  Serial.println("  restart       apply new settings");
}

void runCommand(String line) {
  line.trim();
  if (line.isEmpty()) return;
  if (line == "status") cmdStatus();
  else if (line == "wifi add") cmdWifiAdd();
  else if (line == "wifi clear") cmdWifiClear();
  else if (line == "token") cmdToken();
  else if (line == "server" || line.startsWith("server ")) cmdServer(line.substring(6));
  else if (line.startsWith("gain ")) cmdGain(line.substring(5));
  else if (line == "restart") ESP.restart();
  else cmdHelp();
}

// ---------------- start ----------------
void setup() {
  pinMode(PIN_AMP, OUTPUT);
  digitalWrite(PIN_AMP, LOW);
  for (int pin : PIN_LEDS) {
    pinMode(pin, OUTPUT);
    digitalWrite(pin, LOW);
  }
  pinMode(PIN_BUTTON, INPUT);  // R27 is the pull-up
  buttonDown = digitalRead(PIN_BUTTON) == LOW;
  Serial.begin(115200);
  delay(300);
  Serial.printf("\nWalkie-Salties firmware %s. Type help for commands.\n", VERSION);
  loadSettings();
  if (networkCount == 0) Serial.println("No WiFi network yet. Type: wifi add");
  if (token.isEmpty()) Serial.println("No token yet. Type: token");

  sendQueue = xQueueCreate(SEND_QUEUE_FRAMES, FRAME_BYTES);
  i2s.setPins(PIN_BCLK, PIN_LRCLK, PIN_DOUT, PIN_DIN, PIN_MCLK);
  if (!sendQueue || !i2s.begin(I2S_MODE_STD, SAMPLE_RATE, I2S_DATA_BIT_WIDTH_32BIT, I2S_SLOT_MODE_STEREO)) {
    Serial.println("Audio could not start. Restarting in 5 s.");
    delay(5000);
    ESP.restart();
  }
  xTaskCreatePinnedToCore(audioTask, "audio", 8192, nullptr, 10, nullptr, 1);
  xTaskCreatePinnedToCore(networkTask, "network", 16384, nullptr, 5, nullptr, 0);
}

void loop() {
  runCommand(readLine());
}
