// Runs the firmware's network and audio code on a PC against a real relay: e2e <url> <token>
// tools/echo_bot.py must be connected to the same channel. Started by run.py.
#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <fcntl.h>
#include <netdb.h>
#include <sys/socket.h>
#include <unistd.h>
#define closesocket close
#endif
#include <chrono>
#include <math.h>
#include <random>
#include <stdio.h>
#include <thread>
#include <vector>
#include "../walkie/adpcm.h"
#include "../walkie/playback.h"
#include "../walkie/session.h"
#include "../walkie/websocket.h"

struct PcLink {
  intptr_t fd = -1;
  bool connect(const RelayUrl &url) {
    addrinfo hints = {}, *found = nullptr;
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;
    if (getaddrinfo(url.host.c_str(), std::to_string(url.port).c_str(), &hints, &found)) return false;
    fd = socket(AF_INET, SOCK_STREAM, 0);
    bool ok = ::connect(fd, found->ai_addr, (int)found->ai_addrlen) == 0;
    freeaddrinfo(found);
#ifdef _WIN32
    u_long on = 1;
    ioctlsocket(fd, FIONBIO, &on);
#else
    fcntl(fd, F_SETFL, O_NONBLOCK);
#endif
    return ok;
  }
  int read(uint8_t *buf, size_t n) {
    int got = (int)recv(fd, (char *)buf, (int)n, 0);
    if (got > 0) return got;
    if (got == 0) return -1;
#ifdef _WIN32
    return WSAGetLastError() == WSAEWOULDBLOCK ? 0 : -1;
#else
    return errno == EAGAIN ? 0 : -1;
#endif
  }
  bool write(const uint8_t *buf, size_t n) {
    return send(fd, (const char *)buf, (int)n, 0) == (int)n;  // far less than the socket buffer holds
  }
  uint32_t now() {
    using namespace std::chrono;
    return (uint32_t)duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count();
  }
  void wait() {
    std::this_thread::sleep_for(std::chrono::milliseconds(2));
  }
  uint32_t random() {
    static std::mt19937 gen(std::random_device{}());
    return gen();
  }
};

static int fail(const char *why) {
  printf("FAIL: %s\n", why);
  return 1;
}

int main(int argc, char **argv) {
#ifdef _WIN32
  WSADATA data;
  WSAStartup(MAKEWORD(2, 2), &data);
#endif
  RelayUrl url;
  if (argc != 3 || !parseRelayUrl(argv[1], url) || url.tls) return fail("usage: e2e ws://host:port/ws token");

  {
    PcLink link;
    static WebSocket<PcLink> ws(link);
    if (!link.connect(url) || ws.handshake(url, "wrong-token", 3000) != 401) return fail("a wrong token should give 401");
    closesocket(link.fd);
  }

  PcLink link;
  static WebSocket<PcLink> ws(link);
  static Playback playback;
  Session session;
  session.send = [&](const char *t) { ws.sendText(t); };
  session.speakerStarted = [&] { playback.begin(); };
  session.speakerStopped = [&] { playback.end(); };
  if (!link.connect(url) || ws.handshake(url, argv[2], 3000) != 101) return fail("can't connect");

  const int FRAMES = 75;  // 3 s
  std::vector<int16_t> expected, played;
  AdpcmState encoder;
  int sent = 0, waitedForSilence = 0;
  bool released = false, echoDone = false;
  uint32_t start = link.now(), talkingSince = 0, nextPop = start;

  while (link.now() - start < 15000) {
    bool open = ws.poll([&](const char *t, size_t n) { session.onText(t, n); },
                        [&](const uint8_t *frame, size_t n) {
                          int16_t pcm[FRAME_SAMPLES];
                          if (decodeFrame(frame, n, pcm)) playback.push(pcm, FRAME_SAMPLES);
                        });
    if (!open) return fail("the relay closed the connection");
    if (session.welcomed() && !released) {
      if (session.peers().empty() || !session.peers()[0].online) return fail("the echo bot isn't online");
      session.setButton(true);
    }
    if (session.talk() == Session::Talk::Blocked) return fail("not allowed to talk");
    if (session.talk() == Session::Talk::Talking) {
      if (!talkingSince) talkingSince = link.now();
      while (sent < FRAMES && link.now() - talkingSince >= (uint32_t)sent * 40) {
        int16_t pcm[FRAME_SAMPLES], decoded[FRAME_SAMPLES];
        uint8_t frame[FRAME_BYTES];
        for (size_t i = 0; i < FRAME_SAMPLES; i++) {
          double t = (double)(sent * FRAME_SAMPLES + i) / SAMPLE_RATE;
          pcm[i] = (int16_t)(8000 * sin(2 * M_PI * (200 + 300 * t) * t));  // rising tone, so every moment is different
        }
        encodeFrame(encoder, (uint16_t)sent, pcm, frame);
        decodeFrame(frame, sizeof(frame), decoded);
        expected.insert(expected.end(), decoded, decoded + FRAME_SAMPLES);
        if (!ws.sendBinary(frame, sizeof(frame))) return fail("send failed");
        sent++;
      }
      if (sent == FRAMES) {
        session.setButton(false);
        released = true;
      }
    }
    while ((int32_t)(link.now() - nextPop) >= 0) {  // the speaker takes 10 ms at a time
      int16_t out[160];
      if (playback.pop(out, 160)) played.insert(played.end(), out, out + 160);
      else if (!played.empty() && session.speaker().empty() && ++waitedForSilence > 20) echoDone = true;
      nextPop += 10;
    }
    if (echoDone) break;
    link.wait();
  }
  closesocket(link.fd);
  printf("  sent %.2f s, heard %.2f s back, skipped %d samples\n", expected.size() / 16000.0, played.size() / 16000.0, (int)playback.skipped());
  if (!echoDone) return fail("no complete echo within 15 s");
  if (played != expected) return fail("the echo differs from what was sent");
  printf("end-to-end test passed: every sample came back unchanged, with no gaps\n");
  return 0;
}
