// Tests for the parts of the firmware that don't need an ESP32. Run with run.py.
#include <math.h>
#include <stdio.h>
#include <string>
#include <vector>
#include "../walkie/adpcm.h"
#include "../walkie/playback.h"
#include "../walkie/session.h"
#include "../walkie/websocket.h"

static int failures = 0;
#define CHECK(x)                                          \
  do {                                                    \
    if (!(x)) {                                           \
      printf("FAIL %s:%d  %s\n", __FILE__, __LINE__, #x); \
      failures++;                                         \
    }                                                     \
  } while (0)

// ---------------- ADPCM ----------------
static void testAdpcm() {
  AdpcmState state;
  std::vector<int16_t> in(FRAME_SAMPLES * 25), out(in.size());
  for (size_t i = 0; i < in.size(); i++) {
    double t = (double)i / SAMPLE_RATE;
    in[i] = (int16_t)(6000 * sin(2 * M_PI * 300 * t) + 3000 * sin(2 * M_PI * 1100 * t));
  }
  uint8_t frame[FRAME_BYTES];
  for (size_t f = 0; f < 25; f++) {
    encodeFrame(state, (uint16_t)(65530 + f), &in[f * FRAME_SAMPLES], frame);
    CHECK((frame[2] | frame[3] << 8) == (uint16_t)(65530 + f));
    CHECK(decodeFrame(frame, sizeof(frame), &out[f * FRAME_SAMPLES]));
  }
  double signal = 0, noise = 0;
  for (size_t i = 0; i < in.size(); i++) {
    signal += (double)in[i] * in[i];
    noise += pow(in[i] - out[i], 2);
  }
  double snr = 10 * log10(signal / noise);
  printf("  ADPCM quality: %.1f dB\n", snr);
  CHECK(snr > 25);

  // Full-scale noise must not overflow.
  srand(1);
  for (int n = 0; n < 200; n++) {
    for (size_t i = 0; i < FRAME_SAMPLES; i++) in[i] = rand() % 2 ? 32767 : -32768;
    encodeFrame(state, 0, in.data(), frame);
    CHECK(decodeFrame(frame, sizeof(frame), out.data()));
  }
  CHECK(!decodeFrame(frame, sizeof(frame) - 1, out.data()));
  frame[6] = 89;
  CHECK(!decodeFrame(frame, sizeof(frame), out.data()));
  frame[6] = 0;
  frame[0] = 2;
  CHECK(!decodeFrame(frame, sizeof(frame), out.data()));
}

// ---------------- playback ----------------
static void testPlayback() {
  static Playback p;
  int16_t in[640], out[160];
  int16_t next = 1, expected = 1;
  auto push = [&] {
    for (int16_t &s : in) s = next++;
    p.push(in, 640);
  };
  auto popIsNext = [&] {
    bool real = p.pop(out, 160);
    for (int16_t s : out) {
      if (real && s != expected++) return false;
    }
    return real;
  };
  CHECK(!p.pop(out, 160) && out[0] == 0);
  p.begin();
  for (int i = 0; i < 3; i++) push();
  CHECK(!p.pop(out, 160));  // 120 ms is not enough to start
  push();
  for (int i = 0; i < 16; i++) CHECK(popIsNext());
  CHECK(!p.pop(out, 160));  // ran dry
  push();
  CHECK(!p.pop(out, 160));  // waits again
  p.end();
  for (int i = 0; i < 4; i++) CHECK(popIsNext());  // the end plays straight away
  CHECK(!p.pop(out, 160));

  p.begin();
  for (int i = 0; i < 60; i++) push();  // 2.4 s at once, after a stall
  CHECK(p.waiting() <= Playback::CAPACITY);
  CHECK(p.waiting() + p.skipped() == 60 * 640);
  CHECK(p.pop(out, 160));
  size_t left = p.waiting();
  int16_t first = out[0];
  while (p.waiting() >= 160) p.pop(out, 160);
  CHECK((int16_t)(first + 160 + left - 1) == (int16_t)(next - 1));  // the newest audio is what's kept
}

// ---------------- session ----------------
struct SessionTest {
  Session s;
  std::vector<std::string> sent;
  int started = 0, stopped = 0;
  SessionTest() {
    s.send = [this](const char *t) { sent.push_back(t); };
    s.speakerStarted = [this] { started++; };
    s.speakerStopped = [this] { stopped++; };
  }
  void text(const std::string &t) {
    s.onText(t.c_str(), t.size());
  }
  void welcome(const char *speaker = "null") {
    s.reset();
    text(std::string("{\"type\":\"welcome\",\"id\":\"salt-1\",\"name\":\"Caleb\",\"channel\":\"main\",\"max_talk_s\":120.0,\"speaker\":") + speaker
         + ",\"peers\":[{\"id\":\"salt-2\",\"name\":\"Zach\",\"online\":true},{\"id\":\"salt-3\",\"name\":\"Ethan\",\"online\":false}]}");
  }
};
using Talk = Session::Talk;
static const std::string TALK = "{\"type\":\"talk\"}", RELEASE = "{\"type\":\"release\"}";

static void testSession() {
  {
    SessionTest t;
    t.welcome();
    CHECK(t.s.welcomed() && t.s.id() == "salt-1" && t.s.name() == "Caleb");
    CHECK(t.s.peers().size() == 2 && t.s.peers()[0].online && !t.s.peers()[1].online);
    t.text("{\"type\":\"presence\",\"peers\":[{\"id\":\"salt-2\",\"name\":\"Zach\",\"online\":false},{\"id\":\"salt-3\",\"name\":\"Ethan\",\"online\":true}]}");
    CHECK(!t.s.peers()[0].online && t.s.peers()[1].online);

    t.s.setButton(true);
    t.s.setButton(true);
    CHECK(t.sent == std::vector<std::string>{TALK} && t.s.talk() == Talk::Requested);
    t.text("{\"type\":\"granted\"}");
    CHECK(t.s.talk() == Talk::Talking);
    t.s.setButton(false);
    CHECK(t.sent.back() == RELEASE && t.sent.size() == 2 && t.s.talk() == Talk::Idle);
  }
  for (const char *no : {"{\"type\":\"busy\",\"speaker\":\"salt-2\"}", "{\"type\":\"revoked\",\"reason\":\"too_long\"}"}) {
    SessionTest t;  // refused or cut off: nothing more is sent until the button is pressed again
    t.welcome();
    t.s.setButton(true);
    t.text(no);
    CHECK(t.s.talk() == Talk::Blocked);
    t.text("{\"type\":\"idle\"}");
    t.s.setButton(true);
    t.s.setButton(false);
    CHECK(t.sent.size() == 1 && t.s.talk() == Talk::Idle);
    t.s.setButton(true);
    CHECK(t.sent.size() == 2 && t.s.talk() == Talk::Requested);
  }
  {
    SessionTest t;  // released before the grant arrives
    t.welcome();
    t.s.setButton(true);
    t.s.setButton(false);
    t.text("{\"type\":\"granted\"}");
    CHECK(t.s.talk() == Talk::Idle && t.sent.size() == 2);
  }
  {
    SessionTest t;  // latched button at power-up, and again after losing the connection mid-sentence
    t.s.setButton(true);
    t.welcome();
    CHECK(t.sent.empty() && t.s.talk() == Talk::Blocked);
    t.s.setButton(false);
    t.s.setButton(true);
    t.text("{\"type\":\"granted\"}");
    CHECK(t.s.talk() == Talk::Talking);
    t.welcome();
    CHECK(t.sent.size() == 1 && t.s.talk() == Talk::Blocked);
    t.s.setButton(false);
    CHECK(t.sent.size() == 1 && t.s.talk() == Talk::Idle);
  }
  {
    SessionTest t;  // hearing others, including joining halfway and losing the connection
    t.welcome("\"salt-2\"");
    CHECK(t.started == 1 && t.s.speaker() == "salt-2");
    t.text("{\"type\":\"idle\"}");
    CHECK(t.stopped == 1 && t.s.speaker().empty());
    t.text("{\"type\":\"talking\",\"id\":\"salt-3\"}");
    t.s.reset();
    CHECK(t.started == 2 && t.stopped == 2 && !t.s.welcomed());
  }
  {
    SessionTest t;  // nonsense is ignored
    t.welcome();
    for (const char *bad : {"", "{", "[]", "null", "{\"type\":5}", "{\"type\":\"new-thing\"}", "{\"type\":\"presence\"}", "{\"type\":\"presence\",\"peers\":[1,null]}"}) t.text(bad);
    CHECK(t.s.welcomed() && t.s.talk() == Talk::Idle && t.sent.empty());
  }
}

// ---------------- WebSocket ----------------
struct FakeLink {
  std::string in, out;
  size_t at = 0, most = 1000000;
  bool closed = false;
  uint32_t time = 0;
  int read(uint8_t *buf, size_t n) {
    size_t left = in.size() - at;
    if (left == 0) return closed ? -1 : 0;
    n = std::min({n, left, most});
    memcpy(buf, in.data() + at, n);
    at += n;
    return (int)n;
  }
  bool write(const uint8_t *buf, size_t n) {
    out.append((const char *)buf, n);
    return !closed;
  }
  uint32_t now() {
    return time;
  }
  void wait() {
    time += 2;
  }
  uint32_t random() {
    return 0x9E3779B9u * ++seed;
  }
  uint32_t seed = 0;
};

static std::string serverFrame(uint8_t first, const std::string &payload) {
  std::string f(1, (char)first);
  if (payload.size() < 126) f += (char)payload.size();
  else f += std::string(1, 126) + (char)(payload.size() >> 8) + (char)(payload.size() & 0xFF);
  return f + payload;
}

static std::string unmask(const std::string &f) {
  size_t n = f[1] & 0x7F, at = 2;
  if (n == 126) {
    n = (uint8_t)f[2] << 8 | (uint8_t)f[3];
    at = 4;
  }
  std::string out;
  for (size_t i = 0; i < n; i++) out += f[at + 4 + i] ^ f[at + (i & 3)];
  return out;
}

static void testWebSocket() {
  RelayUrl url;
  CHECK(parseRelayUrl("wss://walkie.example/ws", url) && url.tls && url.host == "walkie.example" && url.port == 443 && url.path == "/ws");
  CHECK(parseRelayUrl("ws://192.168.1.5:8002/ws", url) && !url.tls && url.host == "192.168.1.5" && url.port == 8002);
  for (const char *bad : {"", "http://x/ws", "ws://", "ws://:80/", "ws://h:0/", "ws://h:99999/", "ws://h:8x/", "ws://h/a b", "ws://h/\r\nX: y"}) CHECK(!parseRelayUrl(bad, url));
  parseRelayUrl("ws://relay:8002/ws", url);

  const std::string big = "HTTP/1.1 101 Switching Protocols\r\nReport-To: " + std::string(6000, 'x') + "\r\nUpgrade: websocket\r\n\r\n";
  for (size_t most : {1u, 7u, 1000000u}) {  // however the bytes are split up
    FakeLink link;
    link.most = most;
    WebSocket<FakeLink> ws(link);
    std::string longText(300, 'a');
    link.in = big + serverFrame(0x81, "hi") + serverFrame(0x81, longText) + serverFrame(0x82, std::string("\0\1\2", 3)) + serverFrame(0x89, "ping!")
              + serverFrame(0x01, "split ") + serverFrame(0x89, "") + serverFrame(0x00, "in ") + serverFrame(0x80, "three") + serverFrame(0x81, "");
    CHECK(ws.handshake(url, "secret", 1000) == 101);
    CHECK(link.out.find("GET /ws HTTP/1.1\r\nHost: relay:8002\r\n") == 0 && link.out.find("\r\nAuthorization: Bearer secret\r\n") != std::string::npos);
    link.out.clear();
    std::vector<std::string> got;
    auto text = [&](const char *t, size_t n) { got.push_back("T" + std::string(t, n)); };
    auto binary = [&](const uint8_t *b, size_t n) { got.push_back("B" + std::string((const char *)b, n)); };
    CHECK(ws.poll(text, binary));
    CHECK((got == std::vector<std::string>{"Thi", "T" + longText, std::string("B\0\1\2", 4), "Tsplit in three", "T"}));
    CHECK((uint8_t)link.out[0] == 0x8A && unmask(link.out) == "ping!");

    link.out.clear();
    std::string payload(328, 'z');
    CHECK(ws.sendBinary((const uint8_t *)payload.data(), payload.size()));
    CHECK((uint8_t)link.out[0] == 0x82 && (link.out[1] & 0x80) && unmask(link.out) == payload);
    CHECK(!ws.sendBinary((const uint8_t *)payload.data(), 1501) && ws.isOpen());

    link.in += serverFrame(0x88, std::string("\x0F\xA0", 2) + "replaced");
    CHECK(!ws.poll(text, binary) && ws.closeCode() == 4000);
    CHECK(!ws.sendText("x"));
  }
  auto ignore = [](const void *, size_t) {};
  struct {
    const char *what;
    std::string frame;
  } bad[] = {{"masked", std::string("\x81\x81", 2) + "abcde"}, {"64-bit length", std::string("\x82\x7F", 2) + std::string(8, '\1')}, {"too big", serverFrame(0x82, std::string(4097, 'x'))},
             {"split too big", serverFrame(0x02, std::string(4000, 'x')) + serverFrame(0x80, std::string(97, 'x'))}, {"reserved opcode", serverFrame(0x83, "x")},
             {"orphan continuation", serverFrame(0x80, "x")}, {"message inside a message", serverFrame(0x01, "x") + serverFrame(0x81, "y")}, {"long ping", serverFrame(0x89, std::string(126, 'x'))},
             {"split ping", serverFrame(0x09, "x")}, {"compressed", serverFrame(0xC1, "x")}};
  for (auto &b : bad) {
    FakeLink link;
    WebSocket<FakeLink> ws(link);
    link.in = big + b.frame;
    CHECK(ws.handshake(url, "t", 1000) == 101);
    if (ws.poll(ignore, ignore)) {
      printf("FAIL accepted a bad frame: %s\n", b.what);
      failures++;
    }
  }
  {
    FakeLink link;  // biggest allowed message
    WebSocket<FakeLink> ws(link);
    link.in = big + serverFrame(0x82, std::string(4096, 'x'));
    size_t size = 0;
    ws.handshake(url, "t", 1000);
    CHECK(ws.poll(ignore, [&](const uint8_t *, size_t n) { size = n; }) && size == 4096);
    link.out.clear();
    link.time += 29000;
    CHECK(ws.poll(ignore, ignore) && link.out.empty());
    link.time += 2000;
    CHECK(ws.poll(ignore, ignore) && ws.poll(ignore, ignore));
    CHECK(link.out.size() == 6 && (uint8_t)link.out[0] == 0x89);  // quiet for 30 s: one ping
    link.in += serverFrame(0x8A, "");
    CHECK(ws.poll(ignore, ignore));
    link.time += 40000;
    CHECK(ws.poll(ignore, ignore) && link.out.size() == 12);  // the answer counted, so it pings again
    link.time += 6000;
    CHECK(!ws.poll(ignore, ignore));  // nothing for 45 s
  }
  for (auto &answer : std::vector<std::pair<std::string, int>>{
         {"HTTP/1.1 401 Unauthorized\r\n\r\nbad token", 401}, {"HTTP/1.1 502 Bad Gateway\r\n\r\n", 502}, {"SSH-2.0-nope\r\n\r\n", 0}, {"HTTP/1.1 101", 0}, {"", 0}, {std::string(20000, 'x'), 0}}) {
    FakeLink link;
    WebSocket<FakeLink> ws(link);
    link.in = answer.first;
    CHECK(ws.handshake(url, "t", 1000) == answer.second && !ws.isOpen());
  }
}

int main() {
  testAdpcm();
  testPlayback();
  testSession();
  testWebSocket();
  printf(failures ? "%d checks failed\n" : "unit tests passed\n", failures);
  return failures != 0;
}
