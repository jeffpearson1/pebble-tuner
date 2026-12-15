#pragma once
// Pitch detection for 16 kHz mono PCM. Pure C with no Pebble dependencies, so it
// can be unit-tested on a desktop (see test/test_pitch.c).
#include <stdint.h>
#include <stddef.h>

#define PITCH_SAMPLE_RATE 16000
#define PITCH_MIN_HZ 40.0f
#define PITCH_MAX_HZ 1100.0f

// Clear the audio history (call when (re)starting capture).
void pitch_reset(void);

// Append newly captured samples to the analysis buffer.
void pitch_push(const int16_t *samples, size_t count);

// Analyse the most recent ~100 ms of audio. Returns the fundamental frequency
// in Hz, or 0 if the signal is too quiet, not periodic, or the buffer is not
// yet full.
float pitch_detect(void);

// log2(x) for x > 0, without libm.
float pitch_log2(float x);

// Equal-tempered frequency of a MIDI note (A4 = 69 = 440 Hz).
float pitch_midi_to_freq(int midi);
