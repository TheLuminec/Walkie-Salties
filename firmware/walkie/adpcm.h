// IMA ADPCM: 16-bit audio in 4 bits per sample. One frame is 40 ms.
// Plain C++ (no Arduino), so it can be tested on a PC.
#pragma once
#include <stddef.h>
#include <stdint.h>

const int SAMPLE_RATE = 16000;
const size_t FRAME_SAMPLES = 640;                           // 40 ms
const size_t FRAME_HEADER = 4;                              // codec, flags, sequence (see docs/PROTOCOL.md)
const size_t FRAME_BYTES = FRAME_HEADER + 4 + FRAME_SAMPLES / 2;  // 328
const uint8_t CODEC_ADPCM = 1;

struct AdpcmState {
  int predictor = 0;
  int index = 0;
};

inline int adpcmStep(int index) {
  static const int16_t steps[89] = {
    7,    8,    9,    10,   11,   12,   13,   14,   16,   17,   19,   21,   23,    25,    28,    31,    34,    37,
    41,   45,   50,   55,   60,   66,   73,   80,   88,   97,   107,  118,  130,   143,   157,   173,   190,   209,
    230,  253,  279,  307,  337,  371,  408,  449,  494,  544,  598,  658,  724,   796,   876,   963,   1060,  1166,
    1282, 1411, 1552, 1707, 1878, 2066, 2272, 2499, 2749, 3024, 3327, 3660, 4026,  4428,  4871,  5358,  5894,  6484,
    7132, 7845, 8630, 9493, 10442, 11487, 12635, 13899, 15289, 16818, 18500, 20350, 22385, 24623, 27086, 29794, 32767};
  return steps[index];
}

// Applies one 4-bit code. The encoder runs this too, so both sides stay in step.
inline int16_t adpcmApply(AdpcmState &s, uint8_t code) {
  static const int8_t indexChange[8] = {-1, -1, -1, -1, 2, 4, 6, 8};
  int step = adpcmStep(s.index);
  int diff = step >> 3;
  if (code & 4) diff += step;
  if (code & 2) diff += step >> 1;
  if (code & 1) diff += step >> 2;
  s.predictor += (code & 8) ? -diff : diff;
  if (s.predictor > 32767) s.predictor = 32767;
  if (s.predictor < -32768) s.predictor = -32768;
  s.index += indexChange[code & 7];
  if (s.index < 0) s.index = 0;
  if (s.index > 88) s.index = 88;
  return (int16_t)s.predictor;
}

inline uint8_t adpcmEncodeSample(AdpcmState &s, int16_t sample) {
  int step = adpcmStep(s.index);
  int diff = sample - s.predictor;
  uint8_t code = 0;
  if (diff < 0) {
    code = 8;
    diff = -diff;
  }
  if (diff >= step) {
    code |= 4;
    diff -= step;
  }
  if (diff >= step >> 1) {
    code |= 2;
    diff -= step >> 1;
  }
  if (diff >= step >> 2) code |= 1;
  adpcmApply(s, code);
  return code;
}

// FRAME_SAMPLES samples in, FRAME_BYTES bytes out.
inline void encodeFrame(AdpcmState &s, uint16_t sequence, const int16_t *samples, uint8_t *frame) {
  frame[0] = CODEC_ADPCM;
  frame[1] = 0;
  frame[2] = sequence & 0xFF;
  frame[3] = sequence >> 8;
  frame[4] = s.predictor & 0xFF;
  frame[5] = (s.predictor >> 8) & 0xFF;
  frame[6] = s.index;
  frame[7] = 0;
  for (size_t i = 0; i < FRAME_SAMPLES; i += 2) {
    uint8_t low = adpcmEncodeSample(s, samples[i]);
    uint8_t high = adpcmEncodeSample(s, samples[i + 1]);
    frame[8 + i / 2] = low | (high << 4);
  }
}

// Returns false for a frame that isn't exactly one ADPCM frame.
inline bool decodeFrame(const uint8_t *frame, size_t size, int16_t *samples) {
  if (size != FRAME_BYTES || frame[0] != CODEC_ADPCM || frame[6] > 88) return false;
  AdpcmState s;
  s.predictor = (int16_t)(frame[4] | (frame[5] << 8));
  s.index = frame[6];
  for (size_t i = 0; i < FRAME_SAMPLES; i += 2) {
    uint8_t b = frame[8 + i / 2];
    samples[i] = adpcmApply(s, b & 0x0F);
    samples[i + 1] = adpcmApply(s, b >> 4);
  }
  return true;
}
