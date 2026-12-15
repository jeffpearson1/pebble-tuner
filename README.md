# Tuner

A Pebble watchapp for tuning guitar, ukulele and bass.

On watches with a raw-audio microphone (Pebble Time 2 `emery`, Pebble 2 Duo
`flint`, Pebble Round 2 `gabbro`) it listens to the instrument and shows:

- the note it matched, large; it turns green when in tune and the watch gives one short buzz
- cents sharp/flat (`+12 cents`), or *Tune up* / *Tune down* when more than 50 cents off
- a ±50 cent gauge with a ±5 cent in-tune zone
- the tuning's strings, with the matched string highlighted
- the measured frequency

Older watches (basalt, chalk, diorite) have no raw-audio API, so they get a
reference mode instead: step through the strings to see each note and its
frequency.

## Controls

| Button | Action |
| --- | --- |
| UP / DOWN | Previous / next tuning (remembered between launches) |
| SELECT | Pause / resume listening (reference mode: next string) |

Tunings: Guitar standard, Drop D, DADGAD, Open G, Ukulele (GCEA), Ukulele low G,
Baritone ukulele (DGBE), Bass (EADG), and Chromatic (any note).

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
