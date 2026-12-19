// Audio maths for walkie_board_test. No Arduino dependencies, so it can also be
// compiled and tested on a PC.
#pragma once
#include <math.h>
#include <stddef.h>
#include <stdint.h>

struct Stats {
  int32_t min, max;  // raw 24-bit codes
  double mean;       // DC offset, codes
  double rms;        // AC only, as a fraction of full scale (1.0 = 2^23)
  bool stuck;        // every sample identical: no live data from the ADC
};

// One channel of interleaved 32-bit I2S frames. The PCM1808 sends 24 bits, MSB first,
// so the sample sits in the top 24 bits of each word. ch: 0 = left, 1 = right.
static inline int32_t sample24(const int32_t *frames, size_t i, int ch) {
  return frames[2 * i + ch] >> 8;
}

static inline Stats channelStats(const int32_t *frames, size_t n, int ch) {
  Stats s = {0, 0, 0, 0, true};
  if (n == 0) return s;
  s.min = s.max = sample24(frames, 0, ch);
  double sum = 0;
  for (size_t i = 0; i < n; i++) {
    int32_t v = sample24(frames, i, ch);
    if (v < s.min) s.min = v;
    if (v > s.max) s.max = v;
    sum += v;
  }
  s.mean = sum / n;
  double sq = 0;
  for (size_t i = 0; i < n; i++) {
    double d = sample24(frames, i, ch) - s.mean;
    sq += d * d;
  }
  s.rms = sqrt(sq / n) / 8388608.0;
  s.stuck = (s.min == s.max);
  return s;
}

// Amplitude of one frequency (Goertzel), as a fraction of full scale.
static inline double toneAmplitude(const int32_t *frames, size_t n, int ch, double freq, double rate) {
  if (n == 0) return 0;
  double w = 2.0 * M_PI * freq / rate, c = 2.0 * cos(w), s1 = 0, s2 = 0;
  for (size_t i = 0; i < n; i++) {
    double s0 = sample24(frames, i, ch) / 8388608.0 + c * s1 - s2;
    s2 = s1;
    s1 = s0;
  }
  double p = s1 * s1 + s2 * s2 - c * s1 * s2;
  return 2.0 * sqrt(p > 0 ? p : 0) / n;
}

static inline double toDb(double x) {
  return 20.0 * log10(x > 1e-9 ? x : 1e-9);
}
