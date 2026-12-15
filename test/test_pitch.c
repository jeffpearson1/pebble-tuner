// Desktop test for src/c/pitch.c using synthetic plucked-string signals.
// Build & run:  gcc -O2 -Wall -Wextra -o /tmp/test_pitch test/test_pitch.c src/c/pitch.c -lm && /tmp/test_pitch
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include "../src/c/pitch.h"

#define FRAME 320  // samples per mic callback (20 ms)

static double noise(void) { return (double)rand() / RAND_MAX * 2.0 - 1.0; }

// Feeds `frames` 20 ms frames of a decaying harmonic tone, analysing every
// 3rd frame (as the app does). Returns worst |cents| error and detection rate.
static void run_tone(double hz, double amp, double noise_amp, const double *harm, int nharm,
                     double *worst_cents, int *detected, int *analysed) {
  int16_t buf[FRAME];
  long n = 0;
  pitch_reset();
  *worst_cents = 0; *detected = 0; *analysed = 0;
  for (int f = 0; f < 75; f++) {  // 1.5 s
    for (int i = 0; i < FRAME; i++, n++) {
      double t = (double)n / PITCH_SAMPLE_RATE;
      double env = exp(-t * 1.2);
      double v = 0;
      for (int h = 0; h < nharm; h++) v += harm[h] * sin(2 * M_PI * hz * (h + 1) * t + h);
      v = v * amp * env + noise_amp * noise();
      if (v > 32767) v = 32767;
      if (v < -32768) v = -32768;
      buf[i] = (int16_t)v;
    }
    pitch_push(buf, FRAME);
    if (f % 3 == 2 && f >= 5) {
      float est = pitch_detect();
      (*analysed)++;
      if (est > 0) {
        (*detected)++;
        double c = fabs(1200.0 * log2(est / hz));
        if (c > *worst_cents) *worst_cents = c;
      } else {
        *worst_cents = fmax(*worst_cents, 0);  // missed detections counted separately
      }
    }
  }
}

int main(void) {
  // Harmonic profiles: guitar-ish (weak fundamental on low strings), nylon/uke.
  const double guitar_low[] = {0.5, 1.0, 0.7, 0.5, 0.3, 0.2};
  const double guitar[] = {1.0, 0.6, 0.4, 0.25, 0.15};
  const double uke[] = {1.0, 0.35, 0.15};
  struct { const char *name; int midi; const double *h; int nh; } notes[] = {
      {"Bass E1", 28, guitar_low, 6}, {"Bass A1", 33, guitar_low, 6},
      {"Gtr E2", 40, guitar_low, 6},  {"Gtr A2", 45, guitar_low, 6},
      {"Gtr D3", 50, guitar, 5},      {"Gtr G3", 55, guitar, 5},
      {"Gtr B3", 59, guitar, 5},      {"Gtr E4", 64, guitar, 5},
      {"Uke C4", 60, uke, 3},         {"Uke E4", 64, uke, 3},
      {"Uke G4", 67, uke, 3},         {"Uke A4", 69, uke, 3},
  };
  const double detunes[] = {-37, -12, 0, 7, 23};
  int failures = 0;

  // log2 / midi helpers.
  for (int m = 20; m < 100; m++) {
    double ref = 440.0 * pow(2.0, (m - 69) / 12.0);
    double got = pitch_midi_to_freq(m);
    if (fabs(1200 * log2(got / ref)) > 0.05) { printf("midi_to_freq(%d) off\n", m); failures++; }
    double l = pitch_log2((float)ref);
    if (fabs(l - log2(ref)) > 1e-5) { printf("log2(%f) off: %f\n", ref, l); failures++; }
  }

  printf("%-8s %7s %9s %10s %8s\n", "note", "detune", "hz", "worst_c", "hit");
  for (size_t i = 0; i < sizeof(notes) / sizeof(notes[0]); i++) {
    for (size_t d = 0; d < sizeof(detunes) / sizeof(detunes[0]); d++) {
      double hz = 440.0 * pow(2.0, (notes[i].midi - 69) / 12.0 + detunes[d] / 1200.0);
      double worst; int det, an;
      run_tone(hz, 6000, 300, notes[i].h, notes[i].nh, &worst, &det, &an);
      // Below 50 Hz the 100 ms window holds only ~4 periods, so allow 5 cents.
      int ok = worst < (hz < 50 ? 5.0 : 3.0) && det >= an - 1;
      if (!ok) failures++;
      printf("%-8s %+7.0f %9.2f %10.2f %4d/%-3d %s\n", notes[i].name, detunes[d], hz, worst, det,
             an, ok ? "" : "FAIL");
    }
  }

  // Quiet input and pure noise should not produce confident pitches.
  {
    int16_t buf[FRAME];
    pitch_reset();
    int false_hits = 0;
    for (int f = 0; f < 75; f++) {
      for (int i = 0; i < FRAME; i++) buf[i] = (int16_t)(20 * noise());
      pitch_push(buf, FRAME);
      if (f >= 5 && pitch_detect() > 0) false_hits++;
    }
    printf("quiet input false detections: %d\n", false_hits);
    if (false_hits) failures++;
    pitch_reset();
    false_hits = 0;
    for (int f = 0; f < 75; f++) {
      for (int i = 0; i < FRAME; i++) buf[i] = (int16_t)(4000 * noise());
      pitch_push(buf, FRAME);
      if (f >= 5 && pitch_detect() > 0) false_hits++;
    }
    printf("white noise false detections: %d / 70\n", false_hits);
    if (false_hits > 7) failures++;
  }

  printf(failures ? "\n%d FAILURES\n" : "\nALL PASS\n", failures);
  return failures != 0;
}
