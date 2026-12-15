// Tuner: a chromatic instrument tuner for Pebble.
//
// On watches with a raw-audio microphone (emery, flint, gabbro; SDK 4.44+)
// it listens to the instrument, finds the nearest note, and shows how many
// cents sharp or flat it is. Works for any instrument or tuning. On older
// watches it falls back to a reference mode that shows a note's frequency.
//
// Buttons: SELECT pauses / resumes listening. In reference mode UP / DOWN
// change the note by a semitone and SELECT returns to A4.
#include <pebble.h>
#include "pitch.h"

#if defined(PBL_MICROPHONE) && !defined(PBL_SDK_FROZEN)
#define HAS_RAW_MIC 1
#else
#define HAS_RAW_MIC 0
#endif

#define FRAMES_PER_ANALYSIS 3     // mic frames are 20 ms; analyse every 60 ms
#define HOLD_FRAMES 75            // keep showing the last note for 1.5 s of silence
#define IDLE_PAUSE_FRAMES 3000    // stop the mic after 60 s with no note (battery)
#define IN_TUNE_CENTS 5
#define NOTE_HYSTERESIS_CENTS 60  // stay on the current note until this far off
#define REF_MIDI_DEFAULT 69       // A4 = 440 Hz
#define REF_MIDI_MIN 24           // C1
#define REF_MIDI_MAX 96           // C7
#define ABS(x) ((x) < 0 ? -(x) : (x))

static const char *NOTE_NAMES[12] = {"C", "C#", "D", "D#", "E", "F",
                                     "F#", "G", "G#", "A", "A#", "B"};

// ---------------------------------------------------------------------------
// State

static Window *s_window;
static Layer *s_canvas;

static bool s_reference_mode = !HAS_RAW_MIC;
static int s_ref_midi = REF_MIDI_DEFAULT;

static bool s_want_listen;        // user wants the mic on
static bool s_listening;          // mic is actually running
static const char *s_status;      // message shown when not listening

static bool s_has_pitch;
static float s_freq;              // latest (median-filtered) frequency
static int s_note = -1;           // MIDI note we are closest to
static float s_cents;             // smoothed offset from that note

#if HAS_RAW_MIC
static float s_hist[3];
static int s_hist_count;
static int s_frame_counter;
static int s_silent_frames;
static int s_suppress_frames;     // ignore audio right after our own vibration
static int s_in_tune_count;
static bool s_vibed;
#endif

// ---------------------------------------------------------------------------
// Helpers

static int round_f(float x) { return (int)(x + (x >= 0 ? 0.5f : -0.5f)); }

static void note_label(int midi, char *buf, size_t len, bool octave) {
  if (octave) {
    snprintf(buf, len, "%s%d", NOTE_NAMES[midi % 12], midi / 12 - 1);
  } else {
    snprintf(buf, len, "%s", NOTE_NAMES[midi % 12]);
  }
}

static void reset_reading(void) {
  s_has_pitch = false;
  s_note = -1;
#if HAS_RAW_MIC
  s_hist_count = 0;
  s_in_tune_count = 0;
  s_vibed = false;
  s_silent_frames = 0;
#endif
}

// ---------------------------------------------------------------------------
// Pitch handling

#if HAS_RAW_MIC
static float cents_between(float freq, int midi) {
  return 1200.0f * pitch_log2(freq / pitch_midi_to_freq(midi));
}

static float median3(float a, float b, float c) {
  if (a > b) { float t = a; a = b; b = t; }
  if (b > c) { b = c; }
  return a > b ? a : b;
}

static void handle_frequency(float freq) {
  // Median of the last three estimates rejects one-off glitches.
  s_hist[s_hist_count % 3] = freq;
  s_hist_count++;
  if (s_hist_count >= 3) freq = median3(s_hist[0], s_hist[1], s_hist[2]);

  // Nearest note, but stick with the current one near the half-way point so
  // the display doesn't flicker between two notes.
  int note = 69 + round_f(12.0f * pitch_log2(freq / 440.0f));
  if (s_has_pitch && s_note >= 0 && note != s_note &&
      ABS(cents_between(freq, s_note)) < NOTE_HYSTERESIS_CENTS) {
    note = s_note;
  }
  if (note < 0 || note > 127) return;

  float cents = cents_between(freq, note);
  if (note != s_note || !s_has_pitch) {
    s_cents = cents;
    s_in_tune_count = 0;
    s_vibed = false;
  } else {
    s_cents = 0.6f * s_cents + 0.4f * cents;
  }
  s_note = note;
  s_freq = freq;
  s_has_pitch = true;
  s_silent_frames = 0;

  // One short buzz when the note settles in tune.
  if (ABS(s_cents) < IN_TUNE_CENTS - 1) {
    if (++s_in_tune_count == 5 && !s_vibed) {
      static const uint32_t segs[] = {60};
      vibes_enqueue_custom_pattern((VibePattern){.durations = segs, .num_segments = 1});
      s_vibed = true;
      s_suppress_frames = 10;
    }
  } else if (ABS(s_cents) > 15) {
    s_in_tune_count = 0;
    s_vibed = false;
  }
}

static void mic_stop(void);

static void mic_data(const int16_t *samples, size_t sample_count, void *context) {
  pitch_push(samples, sample_count);
  if (s_suppress_frames > 0) {
    s_suppress_frames--;
    return;
  }
  if (++s_frame_counter < FRAMES_PER_ANALYSIS) return;
  s_frame_counter = 0;

  float freq = pitch_detect();
  if (freq > 0) {
    handle_frequency(freq);
  } else {
    s_silent_frames += FRAMES_PER_ANALYSIS;
    if (s_silent_frames > HOLD_FRAMES && s_has_pitch) {
      s_has_pitch = false;
      s_hist_count = 0;
    }
    if (s_silent_frames > IDLE_PAUSE_FRAMES) {
      s_want_listen = false;
      mic_stop();
      s_status = "Paused (idle)";
    }
  }
  layer_mark_dirty(s_canvas);
}

static void mic_stopped(MicCaptureStopReason reason, void *context) {
  s_listening = false;
  reset_reading();
  if (reason == MicCaptureStopReasonPermissionRevoked) {
    s_want_listen = false;
    s_status = "Mic not allowed";
  } else {
    s_status = "Paused";  // focus lost / interrupted: resumes on focus
  }
  layer_mark_dirty(s_canvas);
}
#endif

static void mic_start(void) {
#if HAS_RAW_MIC
  if (s_reference_mode || mic_capture_is_active()) return;
  pitch_reset();
  reset_reading();
  s_frame_counter = 0;
  MicCaptureStartResult r = mic_capture_start(
      (MicCaptureHandlers){.data = mic_data, .stopped = mic_stopped}, NULL);
  switch (r) {
    case MicCaptureStartOk:
      s_listening = true;
      s_status = NULL;
      break;
    case MicCaptureStartErrNotForeground:
      break;  // retried when the app gains focus
    case MicCaptureStartErrPermissionDenied:
      s_want_listen = false;
      s_status = "Allow mic in Pebble app";
      break;
    case MicCaptureStartErrUnavailable:
      s_want_listen = false;
      s_reference_mode = true;
      break;
    case MicCaptureStartErrBusy:
      s_want_listen = false;
      s_status = "Mic busy";
      break;
    default:
      s_want_listen = false;
      s_status = "Mic error";
      APP_LOG(APP_LOG_LEVEL_WARNING, "mic_capture_start failed: %d", (int)r);
      break;
  }
  if (s_canvas) layer_mark_dirty(s_canvas);
#endif
}

static void mic_stop(void) {
#if HAS_RAW_MIC
  mic_capture_stop();
#endif
  s_listening = false;
  reset_reading();
}

static void focus_changed(bool in_focus) {
  if (in_focus && s_want_listen && !s_listening) mic_start();
}

// ---------------------------------------------------------------------------
// Drawing

static GColor accent_color(bool in_tune) {
  return in_tune ? PBL_IF_COLOR_ELSE(GColorGreen, GColorWhite)
                 : PBL_IF_COLOR_ELSE(GColorOrange, GColorWhite);
}

static void draw_text(GContext *ctx, const char *text, GFont font, GRect box,
                      GTextAlignment align) {
  graphics_draw_text(ctx, text, font, box, GTextOverflowModeTrailingEllipsis, align, NULL);
}

static void draw_gauge(GContext *ctx, GRect box, bool show_marker, float cents, bool in_tune) {
  int x0 = box.origin.x, w = box.size.w;
  int cy = box.origin.y + box.size.h / 2;
#ifdef PBL_COLOR
  int zone = (IN_TUNE_CENTS * w) / 100;
  graphics_context_set_fill_color(ctx, GColorDarkGreen);
  graphics_fill_rect(ctx, GRect(x0 + w / 2 - zone, cy - 5, 2 * zone + 1, 11), 0, GCornerNone);
#endif
  graphics_context_set_stroke_color(ctx, GColorWhite);
  graphics_draw_line(ctx, GPoint(x0, cy), GPoint(x0 + w, cy));
  for (int c = -50; c <= 50; c += 25) {
    int x = x0 + w / 2 + (c * w) / 100;
    int h = c == 0 ? 8 : 4;
    graphics_draw_line(ctx, GPoint(x, cy - h), GPoint(x, cy + h));
  }
  if (show_marker) {
    float c = cents > 50 ? 50 : (cents < -50 ? -50 : cents);
    int x = x0 + w / 2 + round_f(c * (float)w / 100.0f);
    graphics_context_set_fill_color(ctx, accent_color(in_tune));
    graphics_fill_rect(ctx, GRect(x - 2, box.origin.y, 5, box.size.h), 1, GCornersAll);
  }
}

static void canvas_update(Layer *layer, GContext *ctx) {
  GRect b = layer_get_unobstructed_bounds(layer);
  bool big = b.size.h >= 120;
  int inset = PBL_IF_ROUND_ELSE(b.size.w / 8, 4);

  GRect acc = GRectZero;
  bool has_acc = false;
#if HAS_RAW_MIC
  has_acc = layer_get_mic_accessory_bounds(layer, &acc);
#endif

  GFont f_note = fonts_get_system_font(big ? FONT_KEY_BITHAM_42_BOLD : FONT_KEY_BITHAM_30_BLACK);
  GFont f_side = fonts_get_system_font(FONT_KEY_GOTHIC_24_BOLD);
  GFont f_info = fonts_get_system_font(FONT_KEY_GOTHIC_24_BOLD);
  GFont f_small = fonts_get_system_font(FONT_KEY_GOTHIC_18);

  const int note_h = big ? 50 : 38, info_h = 30, gauge_h = 18, footer_h = has_acc ? 0 : 22;
  int total = note_h + info_h + gauge_h + 8 + footer_h;
  int y = b.origin.y + (b.size.h - total) / 2;
  int x = b.origin.x + inset, w = b.size.w - 2 * inset;

  static char note_buf[16], lower_buf[8], upper_buf[8], info_buf[24], footer_buf[24];
  const char *note = "--", *info = "", *footer = "";
  int shown = -1;  // note whose neighbours are drawn beside it
  bool in_tune = false, marker = false;

  if (s_reference_mode) {
    shown = s_ref_midi;
    int hz100 = round_f(pitch_midi_to_freq(s_ref_midi) * 100.0f);
    snprintf(info_buf, sizeof(info_buf), "%d.%02d Hz", hz100 / 100, hz100 % 100);
    info = info_buf;
    footer = "UP/DOWN: change note";
    in_tune = true;
  } else if (s_has_pitch) {
    shown = s_note;
    int c = round_f(s_cents);
    in_tune = ABS(c) <= IN_TUNE_CENTS;
    marker = true;
    if (in_tune) {
      info = "In tune";
    } else {
      snprintf(info_buf, sizeof(info_buf), "%+d cents", c);
      info = info_buf;
    }
    int hz10 = round_f(s_freq * 10.0f);
    snprintf(footer_buf, sizeof(footer_buf), "%d.%d Hz", hz10 / 10, hz10 % 10);
    footer = footer_buf;
  } else if (s_listening) {
    info = "Play a note";
  } else {
    info = s_status ? s_status : "Paused";
    footer = s_want_listen ? "" : "SELECT to listen";
  }

  // Note, with the neighbouring semitones either side (flat <- note -> sharp).
  if (shown >= 0) {
    note_label(shown, note_buf, sizeof(note_buf), true);
    note = note_buf;
    note_label((shown + 11) % 12, lower_buf, sizeof(lower_buf), false);
    note_label((shown + 1) % 12, upper_buf, sizeof(upper_buf), false);
    graphics_context_set_text_color(ctx, PBL_IF_COLOR_ELSE(GColorDarkGray, GColorWhite));
    int side_y = y + (note_h - 30) / 2 - 2;
    draw_text(ctx, lower_buf, f_side, GRect(x, side_y, w / 4, 30), GTextAlignmentLeft);
    draw_text(ctx, upper_buf, f_side, GRect(x + w - w / 4, side_y, w / 4, 30), GTextAlignmentRight);
    graphics_context_set_text_color(ctx, in_tune ? accent_color(true) : GColorWhite);
  } else {
    graphics_context_set_text_color(ctx, PBL_IF_COLOR_ELSE(GColorDarkGray, GColorWhite));
  }
  draw_text(ctx, note, f_note, GRect(x + w / 6, y - (big ? 10 : 6), w - w / 3, note_h + 10),
            GTextAlignmentCenter);
  y += note_h;

  graphics_context_set_text_color(ctx, s_has_pitch ? accent_color(in_tune) : GColorWhite);
  draw_text(ctx, info, f_info, GRect(x, y - 4, w, info_h), GTextAlignmentCenter);
  y += info_h;
  graphics_context_set_text_color(ctx, GColorWhite);

  if (!s_reference_mode) {
    draw_gauge(ctx, GRect(x + 6, y, w - 12, gauge_h), marker, s_cents, in_tune);
  }
  y += gauge_h + 8;

  if (has_acc) {
    draw_text(ctx, footer, f_small, GRect(acc.origin.x, acc.origin.y + (acc.size.h - 22) / 2,
                                          acc.size.w, 22), GTextAlignmentCenter);
  } else {
    draw_text(ctx, footer, f_small, GRect(x, y - 2, w, footer_h + 2), GTextAlignmentCenter);
  }
}

// ---------------------------------------------------------------------------
// Buttons

static void change_ref_note(int delta) {
  if (!s_reference_mode) return;
  s_ref_midi += delta;
  if (s_ref_midi < REF_MIDI_MIN) s_ref_midi = REF_MIDI_MIN;
  if (s_ref_midi > REF_MIDI_MAX) s_ref_midi = REF_MIDI_MAX;
  layer_mark_dirty(s_canvas);
}

static void up_click(ClickRecognizerRef rec, void *ctx) { change_ref_note(1); }
static void down_click(ClickRecognizerRef rec, void *ctx) { change_ref_note(-1); }

static void select_click(ClickRecognizerRef rec, void *ctx) {
  if (s_reference_mode) {
    s_ref_midi = REF_MIDI_DEFAULT;
  } else if (s_want_listen || s_listening) {
    s_want_listen = false;
    s_status = "Paused";
    mic_stop();
  } else {
    s_want_listen = true;
    mic_start();
  }
  layer_mark_dirty(s_canvas);
}

static void click_config(void *ctx) {
  window_single_repeating_click_subscribe(BUTTON_ID_UP, 150, up_click);
  window_single_repeating_click_subscribe(BUTTON_ID_DOWN, 150, down_click);
  window_single_click_subscribe(BUTTON_ID_SELECT, select_click);
}

// ---------------------------------------------------------------------------
// App lifecycle

static void window_load(Window *window) {
  Layer *root = window_get_root_layer(window);
  s_canvas = layer_create(layer_get_bounds(root));
  layer_set_update_proc(s_canvas, canvas_update);
  layer_add_child(root, s_canvas);
}

static void window_unload(Window *window) {
  layer_destroy(s_canvas);
  s_canvas = NULL;
}

static void init(void) {
  s_window = window_create();
  window_set_background_color(s_window, GColorBlack);
  window_set_click_config_provider(s_window, click_config);
  window_set_window_handlers(s_window, (WindowHandlers){.load = window_load, .unload = window_unload});
  window_stack_push(s_window, true);

  app_focus_service_subscribe_handlers((AppFocusHandlers){.did_focus = focus_changed});
  if (!s_reference_mode) {
    s_want_listen = true;
    mic_start();
  }
}

static void deinit(void) {
  mic_stop();
  app_focus_service_unsubscribe();
  window_destroy(s_window);
}

int main(void) {
  init();
  app_event_loop();
  deinit();
}
