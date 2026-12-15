# Tuner

A chromatic tuner watchapp for Pebble. Play any note on any instrument
(guitar, ukulele with high or low G, bass, violin, voice...) and it shows the
nearest note and how far off you are.

On watches with a raw-audio microphone (Pebble Time 2 `emery`, Pebble 2 Duo
`flint`, Pebble Round 2 `gabbro`) it listens and shows:

- the nearest note, large, with the semitones below and above beside it; it turns green when in tune and the watch gives one short buzz
- cents sharp or flat (`+12 cents`)
- a ±50 cent gauge with a ±5 cent in-tune zone
- the measured frequency

Older watches (basalt, chalk, diorite) have no raw-audio API, so they get a
reference mode instead: UP/DOWN step through notes and show each one's frequency.

## Controls

| Button | Microphone watches | Older watches |
| --- | --- | --- |
| SELECT | Pause / resume listening | Back to A4 (440 Hz) |
| UP / DOWN | — | Up / down a semitone |

The mic stops automatically after 60 s without hearing a note, to save
battery. Press SELECT to resume.

## How it works

`src/c/pitch.c` runs YIN pitch detection on a 100 ms window, decimated to
8 kHz, every 60 ms. It then refines the period at 16 kHz across several
periods for sub-cent precision. The hot loops are integer-only. The app
smooths readings with a 3-sample median and an exponential average.

## Requirements

- Pebble SDK **4.44+** and pebble-tool **5.1.0+** (for the microphone API and emulator mic)
- On the watch: firmware 4.44.3+, and allow *Microphone* for Tuner in the Pebble phone app

## Build & run

```bash
pebble build
pebble install --emulator emery
pebble emu-mic --tone 110        # feed the emulator an A2 tone
pebble emu-mic --live            # or use this computer's microphone
```

## Testing the pitch detector on a desktop

```bash
gcc -O2 -Wall -Wextra -o /tmp/test_pitch test/test_pitch.c src/c/pitch.c -lm && /tmp/test_pitch
```

The test plays synthetic plucked strings from bass E1 to ukulele A4, detuned
by −37 to +23 cents, with added noise. It checks detection rate and accuracy,
and that silence and noise are not detected as notes.
