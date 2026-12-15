// Pitch detection: YIN (de Cheveigné & Kawahara) on a 2x-decimated 8 kHz copy
// of the signal for a cheap, robust period estimate, then a local refinement
// at the full 16 kHz rate with parabolic interpolation for sub-sample accuracy.
//
// Integer arithmetic is used for the heavy inner loops (the watch has no
// hardware float in apps); floats are only used for a few hundred values.
#include "pitch.h"
#include <string.h>

#define RAW_LEN 1600              // 100 ms at 16 kHz
#define DEC_LEN (RAW_LEN / 2)     // 800 samples at 8 kHz
#define DEC_RATE (PITCH_SAMPLE_RATE / 2)
#define W8 600                    // YIN integration window at 8 kHz
#define MIN_LAG 7                 // 8000 / 7   ~ 1140 Hz
#define MAX_LAG 199               // 8000 / 199 ~ 40 Hz  (W8 + MAX_LAG < DEC_LEN)
#define W16 1180                  // refinement window at 16 kHz
#define REFINE_MAX_LAG 400        // W16 + REFINE_MAX_LAG + 4 < RAW_LEN
#define REFINE_SPAN_MAX 8         // largest span refine_lag is asked to search
#define YIN_THRESHOLD 0.15f
#define YIN_FALLBACK 0.30f
#define MIN_VARIANCE 900          // gate: RMS of ~30 (of 32768) at 8 kHz

static int16_t s_raw[RAW_LEN];
static size_t s_fill;
static int16_t s_dec[DEC_LEN];
static float s_cmnd[MAX_LAG + 1];

void pitch_reset(void) {
  s_fill = 0;
  memset(s_raw, 0, sizeof(s_raw));
}

void pitch_push(const int16_t *samples, size_t count) {
  if (count >= RAW_LEN) {
    memcpy(s_raw, samples + (count - RAW_LEN), RAW_LEN * sizeof(int16_t));
    s_fill = RAW_LEN;
    return;
  }
  memmove(s_raw, s_raw + count, (RAW_LEN - count) * sizeof(int16_t));
  memcpy(s_raw + (RAW_LEN - count), samples, count * sizeof(int16_t));
  s_fill += count;
  if (s_fill > RAW_LEN) s_fill = RAW_LEN;
}

static inline uint32_t sq_diff(int32_t a, int32_t b) {
  int32_t d = a - b;
  uint32_t ad = (uint32_t)(d < 0 ? -d : d);
  return ad * ad;  // |d| <= 65535, so this fits in 32 bits
}

// Unnormalised difference function at 16 kHz for one lag.
static uint64_t raw_diff(int lag) {
  uint64_t sum = 0;
  for (int j = 0; j < W16; j++) sum += sq_diff(s_raw[j], s_raw[j + lag]);
  return sum;
}

// Lag (with sub-sample precision) of the deepest minimum of the 16 kHz
// difference function within centre +- span.
static float refine_lag(int centre, int span) {
  uint64_t d[2 * REFINE_SPAN_MAX + 3];
  int lo = centre - span - 1, hi = centre + span + 1;
  if (lo < 1) lo = 1;
  if (hi > REFINE_MAX_LAG) hi = REFINE_MAX_LAG;
  for (int l = lo; l <= hi; l++) d[l - lo] = raw_diff(l);
  int k = 1;
  for (int i = 2; i < hi - lo; i++) if (d[i] < d[k]) k = i;
  float a = (float)d[k - 1], b = (float)d[k], c = (float)d[k + 1];
  float denom = a - 2.0f * b + c;
  float offset = denom > 0 ? 0.5f * (a - c) / denom : 0.0f;
  if (offset > 1.0f) offset = 1.0f;
  if (offset < -1.0f) offset = -1.0f;
  return (float)(lo + k) + offset;
}

float pitch_detect(void) {
  if (s_fill < RAW_LEN) return 0;

  // Decimate to 8 kHz with a [1 2 1]/4 low-pass.
  for (int i = 0; i < DEC_LEN; i++) {
    int j = 2 * i;
    int32_t a = s_raw[j > 0 ? j - 1 : 0];
    int32_t b = s_raw[j];
    int32_t c = s_raw[j + 1];
    s_dec[i] = (int16_t)((a + 2 * b + c) / 4);
  }

  // Loudness gate.
  int64_t sum = 0, sum2 = 0;
  for (int i = 0; i < DEC_LEN; i++) {
    sum += s_dec[i];
    sum2 += (int32_t)s_dec[i] * s_dec[i];
  }
  int64_t mean = sum / DEC_LEN;
  if (sum2 / DEC_LEN - mean * mean < MIN_VARIANCE) return 0;

  // YIN cumulative-mean-normalised difference function.
  uint64_t running = 0;
  s_cmnd[0] = 1.0f;
  for (int tau = 1; tau <= MAX_LAG; tau++) {
    uint64_t d = 0;
    const int16_t *x = s_dec;
    const int16_t *y = s_dec + tau;
    for (int j = 0; j < W8; j++) d += sq_diff(x[j], y[j]);
    running += d;
    s_cmnd[tau] = running ? (float)d * (float)tau / (float)running : 1.0f;
  }

  // First dip below the threshold (then slide to its local minimum).
  int best = -1;
  for (int tau = MIN_LAG; tau < MAX_LAG; tau++) {
    if (s_cmnd[tau] < YIN_THRESHOLD) {
      while (tau + 1 < MAX_LAG && s_cmnd[tau + 1] < s_cmnd[tau]) tau++;
      best = tau;
      break;
    }
  }
  if (best < 0) {
    // No clean dip: accept the global minimum if it is reasonably periodic.
    float min_v = 1e9f;
    for (int tau = MIN_LAG; tau < MAX_LAG; tau++) {
      if (s_cmnd[tau] < min_v) { min_v = s_cmnd[tau]; best = tau; }
    }
    if (min_v > YIN_FALLBACK) return 0;
  }

  // Refine at 16 kHz in two stages: first a single period, then the lag of
  // `mult` whole periods, which divides the interpolation error by `mult`.
  float period = refine_lag(2 * best, 3);
  int mult = (int)((float)(REFINE_MAX_LAG - 6) / (period + 0.2f));
  if (mult > 1) {
    int centre = (int)(period * (float)mult + 0.5f);
    period = refine_lag(centre, 2 + mult / 10) / (float)mult;
  }

  float freq = (float)PITCH_SAMPLE_RATE / period;
  if (freq < PITCH_MIN_HZ || freq > PITCH_MAX_HZ) return 0;
  return freq;
}

float pitch_log2(float x) {
  if (x <= 0) return -1000.0f;
  int e = 0;
  while (x >= 2.0f) { x *= 0.5f; e++; }
  while (x < 1.0f) { x *= 2.0f; e--; }
  if (x > 1.41421356f) { x *= 0.5f; e++; }
  // ln(x) = 2 atanh(y), y = (x-1)/(x+1), |y| <= 0.172
  float y = (x - 1.0f) / (x + 1.0f);
  float y2 = y * y;
  float s = y * (1.0f + y2 * (1.0f / 3 + y2 * (1.0f / 5 + y2 * (1.0f / 7 + y2 / 9))));
  return (float)e + 2.0f * s * 1.44269504f;
}

float pitch_midi_to_freq(int midi) {
  static const float ratio[12] = {
      1.0f,       1.05946309f, 1.12246205f, 1.18920712f, 1.25992105f, 1.33483985f,
      1.41421356f, 1.49830708f, 1.58740105f, 1.68179283f, 1.78179744f, 1.88774863f};
  int d = midi - 69;
  int oct = d >= 0 ? d / 12 : -((-d + 11) / 12);
  float f = 440.0f * ratio[d - oct * 12];
  for (; oct > 0; oct--) f *= 2.0f;
  for (; oct < 0; oct++) f *= 0.5f;
  return f;
}
