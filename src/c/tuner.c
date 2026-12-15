// Tuner: a guitar / ukulele / bass tuner for Pebble.
//
// On watches with a raw-audio microphone (emery, flint, gabbro; SDK 4.44+)
// it listens to the instrument and shows the note, how many cents sharp or
// flat it is, and which string it matched. On older watches it falls back to
// a reference mode that lists each string's note and frequency.
//
// Buttons: UP / DOWN change tuning. SELECT pauses / resumes listening (in
// reference mode it steps through the strings).
#include <pebble.h>
#include "pitch.h"

#if defined(PBL_MICROPHONE) && !defined(PBL_SDK_FROZEN)
#define HAS_RAW_MIC 1
#else
#define HAS_RAW_MIC 0
#endif

#define PERSIST_KEY_TUNING 1
#define FRAME_MS 20               // the mic delivers 320 samples = 20 ms per callback
#define FRAMES_PER_ANALYSIS 3     // analyse every 60 ms
#define HOLD_FRAMES 75            // keep showing the last note for 1.5 s of silence
#define IDLE_PAUSE_FRAMES 3000    // stop the mic after 60 s with no note (battery)
#define IN_TUNE_CENTS 5
#define ABS(x) ((x) < 0 ? -(x) : (x))

// ---------------------------------------------------------------------------
// Tunings (MIDI note numbers, listed in physical string order)

typedef struct {
  const char *name;
  uint8_t count;   // 0 = chromatic (any note)
  uint8_t midi[6];
} Tuning;

static const Tuning TUNINGS[] = {
    {"Guitar", 6, {40, 45, 50, 55, 59, 64}},
    {"Guitar Drop D", 6, {38, 45, 50, 55, 59, 64}},
    {"Guitar DADGAD", 6, {38, 45, 50, 55, 57, 62}},
    {"Guitar Open G", 6, {38, 43, 50, 55, 59, 62}},
    {"Ukulele", 4, {67, 60, 64, 69}},
    {"Ukulele Low G", 4, {55, 60, 64, 69}},
    {"Baritone Uke", 4, {50, 55, 59, 64}},
    {"Bass", 4, {28, 33, 38, 43}},
    {"Chromatic", 0, {0}},
};
#define NUM_TUNINGS ((int)ARRAY_LENGTH(TUNINGS))

static const char *NOTE_NAMES[12] = {"C", "C#", "D", "D#", "E", "F",
                                     "F#", "G", "G#", "A", "A#", "B"};

// ---------------------------------------------------------------------------
// State

static Window *s_window;
static Layer *s_canvas;

static int s_tuning;
static bool s_reference_mode = !HAS_RAW_MIC;
static int s_ref_string;          // selected string in reference mode

static bool s_want_listen;        // user wants the mic on
static bool s_listening;          // mic is actually running
static const char *s_status;      // message shown when not listening

static bool s_has_pitch;
static float s_freq;              // latest smoothed frequency
static int s_target_midi = -1;    // string / note we are tuning towards
static int s_target_string = -1;  // index into the tuning, -1 for chromatic
static float s_cents;             // smoothed offset from target
static int s_hist_count;

#if HAS_RAW_MIC
static float s_hist[3];
static int s_frame_counter;
static int s_suppress_frames;     // ignore audio right after our own vibration
#endif
static int s_silent_frames;
static int s_in_tune_count;
static bool s_vibed;

// ---------------------------------------------------------------------------
// Helpers

static int round_f(float x) { return (int)(x + (x >= 0 ? 0.5f : -0.5f)); }

static void note_label(int midi, char *buf, size_t len) {
  snprintf(buf, len, "%s%d", NOTE_NAMES[midi % 12], midi / 12 - 1);
}

static void reset_reading(void) {
  s_has_pitch = false;
  s_hist_count = 0;
  s_target_midi = -1;
  s_target_string = -1;
  s_in_tune_count = 0;
  s_vibed = false;
  s_silent_frames = 0;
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
  const Tuning *t = &TUNINGS[s_tuning];

  // Median of the last three estimates rejects one-off glitches.
  s_hist[s_hist_count % 3] = freq;
  s_hist_count++;
  if (s_hist_count >= 3) freq = median3(s_hist[0], s_hist[1], s_hist[2]);

  int target, string_idx = -1;
  if (t->count == 0) {
    target = 69 + round_f(12.0f * pitch_log2(freq / 440.0f));
  } else {
    target = t->midi[0];
    string_idx = 0;
    float best = ABS(cents_between(freq, target));
    for (int i = 1; i < t->count; i++) {
      float c = ABS(cents_between(freq, t->midi[i]));
      if (c < best) { best = c; target = t->midi[i]; string_idx = i; }
    }
  }
  if (target < 0 || target > 127) return;

  float cents = cents_between(freq, target);
  if (target != s_target_midi || string_idx != s_target_string || !s_has_pitch) {
    s_cents = cents;
    s_in_tune_count = 0;
    s_vibed = false;
  } else {
    s_cents = 0.6f * s_cents + 0.4f * cents;
  }
  s_target_midi = target;
  s_target_string = string_idx;
  s_freq = freq;
  s_has_pitch = true;
  s_silent_frames = 0;

  // One short buzz when the string settles in tune.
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

static void draw_strings(GContext *ctx, GRect box, const Tuning *t, int highlight,
                         bool in_tune, GFont font) {
  if (t->count == 0) {
    draw_text(ctx, "Any note", font, box, GTextAlignmentCenter);
    return;
  }
  int slot = box.size.w / t->count;
  for (int i = 0; i < t->count; i++) {
    GRect cell = GRect(box.origin.x + i * slot, box.origin.y, slot, box.size.h);
    const char *name = NOTE_NAMES[t->midi[i] % 12];
    if (i == highlight) {
      graphics_context_set_fill_color(ctx, accent_color(in_tune));
      graphics_fill_rect(ctx, grect_inset(cell, GEdgeInsets(1, 2)), 4, GCornersAll);
      graphics_context_set_text_color(ctx, GColorBlack);
    } else {
      graphics_context_set_text_color(ctx, PBL_IF_COLOR_ELSE(GColorLightGray, GColorWhite));
    }
    draw_text(ctx, name, font, GRect(cell.origin.x, cell.origin.y - 3, cell.size.w, cell.size.h + 3),
              GTextAlignmentCenter);
  }
  graphics_context_set_text_color(ctx, GColorWhite);
}

static void canvas_update(Layer *layer, GContext *ctx) {
  GRect b = layer_get_unobstructed_bounds(layer);
  const Tuning *t = &TUNINGS[s_tuning];
  bool big = b.size.h >= 150;
  int inset = PBL_IF_ROUND_ELSE(b.size.w / 8, 4);

  GRect acc = GRectZero;
  bool has_acc = false;
#if HAS_RAW_MIC
  has_acc = layer_get_mic_accessory_bounds(layer, &acc);
#endif

  GFont f_title = fonts_get_system_font(FONT_KEY_GOTHIC_18_BOLD);
  GFont f_note = fonts_get_system_font(big ? FONT_KEY_BITHAM_42_BOLD : FONT_KEY_BITHAM_30_BLACK);
  GFont f_info = fonts_get_system_font(FONT_KEY_GOTHIC_24_BOLD);
  GFont f_small = fonts_get_system_font(FONT_KEY_GOTHIC_18);

  const int title_h = 22, note_h = big ? 48 : 36, info_h = 28, gauge_h = 18,
            strings_h = 24, footer_h = has_acc ? 0 : 20;
  int total = title_h + note_h + info_h + gauge_h + 6 + strings_h + footer_h;
  int y = b.origin.y + (b.size.h - total) / 2;
  int x = b.origin.x + inset, w = b.size.w - 2 * inset;

  static char note_buf[16], info_buf[24], footer_buf[24];
  const char *note = "--", *info = "", *footer = "";
  bool in_tune = false, marker = false;
  int highlight = -1;

  if (s_reference_mode) {
    int midi = t->count ? t->midi[s_ref_string % t->count] : 69;
    highlight = t->count ? s_ref_string % t->count : -1;
    note_label(midi, note_buf, sizeof(note_buf));
    note = note_buf;
    int hz100 = round_f(pitch_midi_to_freq(midi) * 100.0f);
    snprintf(info_buf, sizeof(info_buf), "%d.%02d Hz", hz100 / 100, hz100 % 100);
    info = info_buf;
    footer = t->count ? "SELECT: next string" : "Reference pitch";
    in_tune = true;
  } else if (s_has_pitch) {
    note_label(s_target_midi, note_buf, sizeof(note_buf));
    note = note_buf;
    int c = round_f(s_cents);
    in_tune = ABS(c) <= IN_TUNE_CENTS;
    marker = true;
    highlight = s_target_string;
    if (in_tune) {
      info = "In tune";
    } else if (ABS(c) > 50) {
      info = c < 0 ? "Tune up" : "Tune down";
    } else {
      snprintf(info_buf, sizeof(info_buf), "%+d cents", c);
      info = info_buf;
    }
    int hz10 = round_f(s_freq * 10.0f);
    snprintf(footer_buf, sizeof(footer_buf), "%d.%d Hz", hz10 / 10, hz10 % 10);
    footer = footer_buf;
  } else if (s_listening) {
    info = t->count ? "Play a string" : "Play a note";
  } else {
    info = s_status ? s_status : "Paused";
    footer = s_want_listen ? "" : "SELECT to listen";
  }

  graphics_context_set_text_color(ctx, GColorWhite);
  draw_text(ctx, t->name, f_title, GRect(x, y - 2, w, title_h), GTextAlignmentCenter);
  y += title_h;

  if (s_has_pitch || s_reference_mode) {
    graphics_context_set_text_color(ctx, in_tune ? accent_color(true) : GColorWhite);
  } else {
    graphics_context_set_text_color(ctx, PBL_IF_COLOR_ELSE(GColorDarkGray, GColorWhite));
  }
  draw_text(ctx, note, f_note, GRect(x, y - (big ? 10 : 6), w, note_h + 10), GTextAlignmentCenter);
  y += note_h;

  graphics_context_set_text_color(ctx, s_has_pitch ? accent_color(in_tune) : GColorWhite);
  draw_text(ctx, info, f_info, GRect(x, y - 4, w, info_h), GTextAlignmentCenter);
  y += info_h;
  graphics_context_set_text_color(ctx, GColorWhite);

  if (!s_reference_mode) {
    draw_gauge(ctx, GRect(x + 6, y, w - 12, gauge_h), marker, s_cents, in_tune);
  }
  y += gauge_h + 6;

  draw_strings(ctx, GRect(x, y, w, strings_h), t, highlight, in_tune, f_title);
  y += strings_h;

  if (has_acc) {
    draw_text(ctx, footer, f_small, GRect(acc.origin.x, acc.origin.y + (acc.size.h - 22) / 2,
                                          acc.size.w, 22), GTextAlignmentCenter);
  } else {
    draw_text(ctx, footer, f_small, GRect(x, y - 2, w, footer_h + 2), GTextAlignmentCenter);
  }
}

// ---------------------------------------------------------------------------
// Buttons

static void change_tuning(int delta) {
  s_tuning = (s_tuning + delta + NUM_TUNINGS) % NUM_TUNINGS;
  persist_write_int(PERSIST_KEY_TUNING, s_tuning);
  s_ref_string = 0;
  reset_reading();
  layer_mark_dirty(s_canvas);
}

static void up_click(ClickRecognizerRef rec, void *ctx) { change_tuning(-1); }
static void down_click(ClickRecognizerRef rec, void *ctx) { change_tuning(1); }

static void select_click(ClickRecognizerRef rec, void *ctx) {
  if (s_reference_mode) {
    s_ref_string++;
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
  window_single_click_subscribe(BUTTON_ID_UP, up_click);
  window_single_click_subscribe(BUTTON_ID_DOWN, down_click);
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
  if (persist_exists(PERSIST_KEY_TUNING)) {
    s_tuning = persist_read_int(PERSIST_KEY_TUNING);
    if (s_tuning < 0 || s_tuning >= NUM_TUNINGS) s_tuning = 0;
  }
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
