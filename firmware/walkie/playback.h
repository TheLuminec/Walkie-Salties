// Buffer between the network and the speaker. Audio arrives in bursts and must play smoothly, so it
// waits for a little audio before it starts, and again if it ever runs dry.
// Plain C++ (no Arduino). Not thread-safe: the sketch holds a lock around each call.
#pragma once
#include <stddef.h>
#include <stdint.h>

class Playback {
public:
  static const size_t CAPACITY = 16000;   // 1 s at 16 kHz
  static const size_t START_LEVEL = 2560;  // 160 ms

  // Someone started talking. What is left of the last speaker still plays.
  void begin() {
    ended_ = false;
  }

  // They stopped. Play what is left without waiting for more.
  void end() {
    ended_ = true;
  }

  void push(const int16_t *samples, size_t n) {
    if (n > CAPACITY - START_LEVEL) return;
    if (count_ + n > CAPACITY) {
      // Far behind after a network stall: skip ahead so the conversation stays live.
      size_t skip = count_ - START_LEVEL;
      head_ = (head_ + skip) % CAPACITY;
      count_ = START_LEVEL;
      skipped_ += skip;
    }
    for (size_t i = 0; i < n; i++) buffer_[(head_ + count_ + i) % CAPACITY] = samples[i];
    count_ += n;
  }

  // Always fills n samples. Returns false if it was only silence.
  bool pop(int16_t *out, size_t n) {
    if (!playing_ && (count_ >= START_LEVEL || (ended_ && count_ > 0))) playing_ = true;
    size_t real = playing_ ? (count_ < n ? count_ : n) : 0;
    for (size_t i = 0; i < real; i++) out[i] = buffer_[(head_ + i) % CAPACITY];
    for (size_t i = real; i < n; i++) out[i] = 0;
    head_ = (head_ + real) % CAPACITY;
    count_ -= real;
    if (real < n) playing_ = false;
    return real > 0;
  }

  size_t waiting() const {
    return count_;
  }
  size_t skipped() const {
    return skipped_;
  }

private:
  int16_t buffer_[CAPACITY];
  size_t head_ = 0, count_ = 0, skipped_ = 0;
  bool playing_ = false, ended_ = true;
};
