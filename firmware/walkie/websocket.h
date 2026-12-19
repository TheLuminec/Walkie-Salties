// A small WebSocket client for the relay. Plain C++ (no Arduino): the Link class does the networking.
//
// The client in the ESP32 core can't read more than 1024 bytes of reply headers, and replies that come
// through Cloudflare can be longer. This one has no such limit.
//
// Link must have:
//   int read(uint8_t *buf, size_t n)           bytes read, 0 if none are waiting, -1 if closed
//   bool write(const uint8_t *buf, size_t n)   sends everything or returns false
//   uint32_t now()                             milliseconds
//   void wait()                                a short sleep
//   uint32_t random()
#pragma once
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <string>

struct RelayUrl {
  bool tls = true;
  std::string host;
  uint16_t port = 443;
  std::string path;
};

// Accepts ws://host[:port]/path and wss://host[:port]/path.
inline bool parseRelayUrl(const std::string &url, RelayUrl &out) {
  size_t start;
  if (url.compare(0, 6, "wss://") == 0) {
    out.tls = true;
    out.port = 443;
    start = 6;
  } else if (url.compare(0, 5, "ws://") == 0) {
    out.tls = false;
    out.port = 80;
    start = 5;
  } else {
    return false;
  }
  for (char c : url) {
    if (c <= ' ' || c > '~') return false;
  }
  size_t slash = url.find('/', start);
  std::string host = url.substr(start, slash == std::string::npos ? slash : slash - start);
  out.path = slash == std::string::npos ? "/" : url.substr(slash);
  size_t colon = host.find(':');
  if (colon != std::string::npos) {
    std::string port = host.substr(colon + 1);
    if (port.empty() || port.size() > 5 || port.find_first_not_of("0123456789") != std::string::npos) return false;
    long n = atol(port.c_str());
    if (n < 1 || n > 65535) return false;
    out.port = (uint16_t)n;
    host = host.substr(0, colon);
  }
  out.host = host;
  return !host.empty();
}

template<class Link> class WebSocket {
public:
  static const size_t MAX_MESSAGE = 4096;
  static const size_t MAX_SEND = 1500;
  static const uint32_t PING_AFTER_MS = 30000;  // nothing received for this long: check the link
  static const uint32_t DEAD_AFTER_MS = 45000;  // still nothing: give up

  explicit WebSocket(Link &link) : link_(link) {}

  // Sends the upgrade request and waits for the answer. Returns the HTTP status: 101 means
  // connected, 401 means the token is wrong, 0 means no usable answer.
  int handshake(const RelayUrl &url, const std::string &token, uint32_t timeoutMs) {
    reset();
    uint8_t key[16];
    for (int i = 0; i < 16; i++) key[i] = link_.random() >> 24;
    std::string host = url.host;
    if (url.port != (url.tls ? 443 : 80)) host += ":" + std::to_string(url.port);
    std::string request = "GET " + url.path + " HTTP/1.1\r\nHost: " + host
                          + "\r\nUpgrade: websocket\r\nConnection: Upgrade\r\nSec-WebSocket-Version: 13\r\nSec-WebSocket-Key: " + base64(key, 16)
                          + "\r\nUser-Agent: walkie-salties\r\nAuthorization: Bearer " + token + "\r\n\r\n";
    if (!link_.write((const uint8_t *)request.data(), request.size())) return 0;

    // Read one byte at a time, so nothing after the headers is swallowed. Only the first line matters.
    char status[16] = {0};
    size_t total = 0;
    int newlines = 0;
    uint32_t start = link_.now();
    while (newlines < 2) {
      uint8_t c;
      int n = link_.read(&c, 1);
      if (n < 0 || total > 16384 || link_.now() - start > timeoutMs) return 0;
      if (n == 0) {
        link_.wait();
        continue;
      }
      if (total < sizeof(status) - 1) status[total] = (char)c;
      total++;
      if (c == '\n') newlines++;
      else if (c != '\r') newlines = 0;
    }
    if (strncmp(status, "HTTP/1.", 7) != 0) return 0;
    int code = atoi(status + 9);
    open_ = code == 101;
    lastReceived_ = link_.now();
    return code;
  }

  bool sendText(const char *text) {
    return send(0x1, (const uint8_t *)text, strlen(text));
  }
  bool sendBinary(const uint8_t *data, size_t n) {
    return send(0x2, data, n);
  }

  // Handles everything that has arrived. Calls onText(const char *, size_t) and
  // onBinary(const uint8_t *, size_t). Returns false once the connection is over.
  template<class OnText, class OnBinary> bool poll(OnText onText, OnBinary onBinary) {
    uint8_t chunk[512];
    while (open_) {
      int n = link_.read(chunk, sizeof(chunk));
      if (n < 0) return fail();
      if (n == 0) break;
      lastReceived_ = link_.now();
      for (size_t i = 0; i < (size_t)n && open_;) i += take(chunk + i, n - i, onText, onBinary);
    }
    if (!open_) return false;
    uint32_t quiet = link_.now() - lastReceived_;
    if (quiet > DEAD_AFTER_MS) return fail();
    if (quiet < PING_AFTER_MS) pinged_ = false;
    else if (!pinged_) pinged_ = send(0x9, nullptr, 0);
    return open_;
  }

  bool isOpen() const {
    return open_;
  }
  // The code the relay closed with, or 0.
  int closeCode() const {
    return closeCode_;
  }

private:
  Link &link_;
  bool open_ = false, pinged_ = false;
  int closeCode_ = 0;
  uint32_t lastReceived_ = 0;

  // The frame being received
  uint8_t header_[4];
  size_t headerHave_ = 0, headerNeed_ = 2;
  size_t payloadNeed_ = 0, payloadHave_ = 0;
  uint8_t control_[125];
  // The message being received, which may be split over several frames
  uint8_t message_[MAX_MESSAGE + 1];
  size_t messageSize_ = 0;
  uint8_t messageType_ = 0;

  uint8_t sendBuffer_[8 + MAX_SEND];

  void reset() {
    open_ = pinged_ = false;
    closeCode_ = 0;
    headerHave_ = payloadNeed_ = payloadHave_ = messageSize_ = 0;
    headerNeed_ = 2;
    messageType_ = 0;
  }

  bool fail() {
    open_ = false;
    return false;
  }

  bool send(uint8_t opcode, const uint8_t *data, size_t n) {
    if (!open_ || n > MAX_SEND) return false;
    size_t at = 0;
    sendBuffer_[at++] = 0x80 | opcode;
    if (n < 126) {
      sendBuffer_[at++] = 0x80 | n;
    } else {
      sendBuffer_[at++] = 0x80 | 126;
      sendBuffer_[at++] = n >> 8;
      sendBuffer_[at++] = n & 0xFF;
    }
    uint8_t mask[4];
    uint32_t r = link_.random();
    memcpy(mask, &r, 4);
    memcpy(sendBuffer_ + at, mask, 4);
    at += 4;
    for (size_t i = 0; i < n; i++) sendBuffer_[at + i] = data[i] ^ mask[i & 3];
    if (!link_.write(sendBuffer_, at + n)) return fail();
    return true;
  }

  // Uses up some of the bytes and returns how many.
  template<class OnText, class OnBinary> size_t take(const uint8_t *in, size_t n, OnText &onText, OnBinary &onBinary) {
    if (headerHave_ < headerNeed_) {
      header_[headerHave_++] = in[0];
      if (headerHave_ < headerNeed_) return 1;
      uint8_t length = header_[1] & 0x7F;
      if (headerNeed_ == 2 && length == 126) {
        headerNeed_ = 4;
        return 1;
      }
      uint8_t opcode = header_[0] & 0x0F;
      bool control = opcode & 0x8;
      payloadNeed_ = headerNeed_ == 4 ? (header_[2] << 8 | header_[3]) : length;
      payloadHave_ = 0;
      bool startsMessage = opcode == 0x1 || opcode == 0x2;
      if (startsMessage) messageSize_ = 0;
      bool bad = (header_[0] & 0x70) || (header_[1] & 0x80)                   // extensions, or masked
                 || length == 127                                             // 64 kB or more
                 || (control && (length > 125 || !(header_[0] & 0x80)))       // control frames are short and whole
                 || (startsMessage && messageType_ != 0)                      // a new message inside another
                 || (opcode == 0x0 && messageType_ == 0)                      // a continuation of nothing
                 || (!control && messageSize_ + payloadNeed_ > MAX_MESSAGE);  // too big
      if (bad || (opcode > 0x2 && !control)) {
        fail();
        return 1;
      }
      if (startsMessage) messageType_ = opcode;
      if (payloadNeed_ == 0) finishFrame(onText, onBinary);
      return 1;
    }
    bool control = header_[0] & 0x08;
    size_t take = payloadNeed_ - payloadHave_ < n ? payloadNeed_ - payloadHave_ : n;
    memcpy(control ? control_ + payloadHave_ : message_ + messageSize_, in, take);
    payloadHave_ += take;
    if (!control) messageSize_ += take;
    if (payloadHave_ == payloadNeed_) finishFrame(onText, onBinary);
    return take;
  }

  template<class OnText, class OnBinary> void finishFrame(OnText &onText, OnBinary &onBinary) {
    uint8_t opcode = header_[0] & 0x0F;
    bool final = header_[0] & 0x80;
    headerHave_ = 0;
    headerNeed_ = 2;
    if (opcode == 0x8) {
      closeCode_ = payloadNeed_ >= 2 ? (control_[0] << 8 | control_[1]) : 1005;
      send(0x8, control_, payloadNeed_ >= 2 ? 2 : 0);
      open_ = false;
    } else if (opcode == 0x9) {
      send(0xA, control_, payloadNeed_);
    } else if (!(opcode & 0x8) && final) {
      uint8_t type = messageType_;
      messageType_ = 0;
      message_[messageSize_] = 0;  // so text can be used as a C string
      if (type == 0x1) onText((const char *)message_, messageSize_);
      else onBinary((const uint8_t *)message_, messageSize_);
    }
  }

  static std::string base64(const uint8_t *in, size_t n) {
    static const char digits[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out;
    for (size_t i = 0; i < n; i += 3) {
      uint32_t v = in[i] << 16 | (i + 1 < n ? in[i + 1] << 8 : 0) | (i + 2 < n ? in[i + 2] : 0);
      out += digits[v >> 18 & 63];
      out += digits[v >> 12 & 63];
      out += i + 1 < n ? digits[v >> 6 & 63] : '=';
      out += i + 2 < n ? digits[v & 63] : '=';
    }
    return out;
  }
};
