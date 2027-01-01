/**
 * M5StickC Plus2 — F3K Timer Remote Control  (LVGL + smooth_ui_toolkit edition)
 *
 * Portrait orientation (135 × 240, rotation = 0, USB-C at top).
 * Use rotation = 2 if the display appears upside-down.
 *
 * C++ port of the MicroPython/UIFlow prototype `f3k-remote.py`, rebuilt on the
 * same foundations as `pandora.cpp` (M5StickCPlus2 + LVGL 9 + smooth_ui_toolkit
 * + ESP-NOW). Unlike Pandora (a passive stopwatch display), this device is an
 * active *remote control*: it receives the timer's "time" broadcasts to show
 * live round/group/section/time context, and sends short "command" broadcasts
 * back to the f3k-timer host (via `plugin_espnow.py`) when the pilot presses
 * a button.
 *
 * Display layout (portrait 135 × 240):
 *
 *   ┌─────────────────────┐  y = 0   (h = 50)
 *   │ R      1   G     A  │  status card — animates GREEN (fly) ↔ RED (no-fly)
 *   ├─────────────────────┤  y = 50  (h = 18)
 *   │ Working Time        │  section text — LVGL auto-scroll marquee
 *   ├─────────────────────┤  y = 68  (h = 40)
 *   │      UN/PAUSE       │  lozenge control — current remote action.
 *   ├─────────────────────┤  y = 109 (1 px divider line)
 *   │                     │
 *   │       02:30         │  event countdown — 7-segment font (seven_segment_65)
 *   │                     │
 *   ├─────────────────────┤  y = 185
 *   │ [ 84% ]          () │  battery badge (left) + RSSI indicator (right)
 *   └─────────────────────┘  y = 240
 *
 * Controls:
 *   Button A (M5.BtnA)  →  Send the currently selected command over ESP-NOW.
 *                          Control card flashes GREEN + a "press" animation.
 *   Button B (M5.BtnB)  →  Cycle to the next command (UN/PAUSE → REW → FWD →
 *                          <SKIP → SKIP> → …). Control card flashes CYAN + a
 *                          "pop" (zoom) animation to draw the eye.
 *   External Button 1 (GPIO 33) → same as Button A / do action.
 *   External Button 2 (GPIO 32) → same as Button B / cycle action.
 *
 * Command mapping (must match plugin_espnow.py's ESPNow.callback()):
 *   UN/PAUSE → pause | REW → skip_back | FWD → skip_fwd
 *   <SKIP    → skip_previous | SKIP>   → skip_next
 *
 * Dependencies (Arduino Library Manager):
 *   - M5StickCPlus2  (M5Stack)
 *   - ArduinoJson >= 6.x  (bblanchon/ArduinoJson)
 *   - lvgl >= 9.3.0  (LVGL)
 *   - smooth_ui_toolkit  (clone https://github.com/Forairaaaaa/smooth_ui_toolkit
 *                          into ~/Documents/Arduino/libraries/)
 *   - esp_now, esp_wifi  (bundled with ESP32 Arduino core)
 *
 * Fonts: uses the same `lv_conf.h` and the same 7-segment LVGL font
 * (`seven_segment_65`, declared exactly as in pandora.cpp) for every visual
 * time element, so both devices render times identically.
 *
 * Note: onDataRecv uses ESP32 Arduino core 3.x (esp-idf 5.x) signature, which
 * also exposes per-packet RSSI via `recv_info->rx_ctrl->rssi` — used here to
 * drive the RSSI indicator directly, instead of MicroPython's peer-table scan.
 * For core 2.x replace esp_now_recv_info_t* with const uint8_t *mac (RSSI is
 * not available without switching to promiscuous mode).
 */

// ── lv_conf.h must be found by LVGL before its own headers ───────────────────
// Arduino IDE looks for lv_conf.h next to the sketch; it is shared with pandora.cpp.
#include "lv_conf.h"

#include <M5StickCPlus2.h>
#include <WiFi.h>
#include <esp_now.h>
#include <esp_wifi.h>
#include <ArduinoJson.h>
#include <freertos/FreeRTOS.h>
#include <freertos/queue.h>

// ── LVGL ──────────────────────────────────────────────────────────────────────
#include <lvgl.h>

// External font — identical declaration to pandora.cpp so both devices share
// one 7-segment font for every visual time element.
LV_FONT_DECLARE(seven_segment_65);

// ── smooth_ui_toolkit ─────────────────────────────────────────────────────────
#include <smooth_ui_toolkit.hpp>
#include <uitk/short_namespace.hpp>

using namespace smooth_ui_toolkit;
using namespace smooth_ui_toolkit::color; // AnimateRgb_t, Rgb_t, blend_*, etc.

// ── Screen dimensions (portrait rotation = 0) ────────────────────────────────
static constexpr int SCR_W = 135;
static constexpr int SCR_H = 240;

// External dual-button unit connected to the M5StickC Plus2 Grove port.
// Buttons are active-low and use the internal pull-ups, matching pandora.cpp.
static constexpr int EXT_BUTTON1_PIN = 33;
static constexpr int EXT_BUTTON2_PIN = 32;
static constexpr unsigned long EXT_BUTTON_DEBOUNCE_MS = 50;

// ── LVGL draw buffer ──────────────────────────────────────────────────────────
static constexpr int LV_BUF_LINES = 40;
static lv_color_t s_lvBuf1[SCR_W * LV_BUF_LINES];

// ── LVGL widget handles ───────────────────────────────────────────────────────
static lv_obj_t *g_card_status = nullptr;       // top card — animates GREEN/RED (no-fly)
static lv_obj_t *g_lbl_tagR = nullptr;          // "R" tag
static lv_obj_t *g_lbl_round = nullptr;         // round number
static lv_obj_t *g_lbl_tagG = nullptr;          // "G" tag
static lv_obj_t *g_lbl_group = nullptr;         // group letter
static lv_obj_t *g_lbl_section = nullptr;       // section description, auto-scroll
static lv_obj_t *g_lbl_bigtime = nullptr;       // event countdown, 7-segment font
static lv_obj_t *g_card_control = nullptr;      // control card — flashes on button press
static lv_obj_t *g_lbl_control = nullptr;       // current command name
static lv_obj_t *g_card_control_next = nullptr; // incoming card during action cycle
static lv_obj_t *g_lbl_control_next = nullptr;  // incoming command name
static lv_obj_t *g_lbl_batt = nullptr;          // battery percentage badge
static lv_obj_t *g_circle_rssi = nullptr;       // RSSI indicator (coloured dot)

// ── smooth_ui_toolkit animation objects ──────────────────────────────────────
static AnimateRgb_t g_anim_status_bg;  // status card: GREEN (fly) ↔ RED (no-fly)
static AnimateRgb_t g_anim_control_bg; // control card: base ↔ press/cycle flash
static AnimateRgb_t g_anim_batt_bg;    // battery badge: good/mid/low
static AnimateRgb_t g_anim_rssi_bg;    // RSSI dot: good/mid/bad

// Colour palette — matches the original UIFlow prototype's bright fills so
// black text stays readable on every card.
static constexpr uint32_t COL_FLY = 0x33FF33;   // bright green — flying allowed
static constexpr uint32_t COL_NOFLY = 0xFF0000; // bright red    — no-fly period

static constexpr uint32_t COL_CONTROL_BASE = 0x80DFFF;  // light blue — idle
static constexpr uint32_t COL_CONTROL_CYCLE = 0xFFFFFF; // white flash — Button B (cycle)
static constexpr uint32_t COL_CONTROL_SEND = 0x33FF33;  // green flash — Button A (sent)

static constexpr uint32_t COL_GOOD = 0x33FF33; // battery/RSSI: good
static constexpr uint32_t COL_MID = 0xFFCC33;  // battery/RSSI: marginal
static constexpr uint32_t COL_BAD = 0xFF0000;  // battery/RSSI: poor

// ── ESP-NOW receive queue ─────────────────────────────────────────────────────
static constexpr int RECV_QUEUE_LEN = 8;
static constexpr int MAX_PACKET_LEN = 251; // ESP-NOW max payload is 250 bytes

struct RecvPacket
{
  uint8_t data[MAX_PACKET_LEN];
  int len;
  int8_t rssi;
  uint32_t rxMs; // millis() at receipt, used to anchor the self-clocked countdown
};

static QueueHandle_t s_recvQueue = nullptr;
static const uint8_t s_broadcastAddr[6] = {0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF};

// ── Tone sequencer (ported from pandora.cpp for consistent audio feedback) ───
struct ToneStep
{
  uint16_t freq;
  uint16_t ms;
};
static ToneStep s_toneSeq[4] = {};
static int s_toneCount = 0;
static int s_toneIdx = 0;
static uint32_t s_toneNext = 0;

static void playTones(const ToneStep *notes, int count)
{
  for (int i = 0; i < count && i < 4; i++)
    s_toneSeq[i] = notes[i];
  s_toneCount = count;
  s_toneIdx = 0;
  s_toneNext = 0; // fire immediately on next updateToneSeq()
}

static void updateToneSeq()
{
  if (s_toneIdx >= s_toneCount)
    return;
  uint32_t now = millis();
  if (now < s_toneNext)
    return;
  M5.Speaker.tone(s_toneSeq[s_toneIdx].freq, s_toneSeq[s_toneIdx].ms);
  s_toneNext = now + s_toneSeq[s_toneIdx].ms;
  s_toneIdx++;
}

static void beepCycle()
{
  static const ToneStep seq[] = {{1500, 60}}; // short blip
  playTones(seq, 1);
}

static void beepSend()
{
  static const ToneStep seq[] = {{1200, 80}, {1800, 100}}; // ascending "sent" chirp
  playTones(seq, 2);
}

// ── Remote command list (cycled with Button B, sent with Button A) ──────────
// Names match the keys plugin_espnow.py's ESPNow.callback() maps to player
// commands: UN/PAUSE→pause, REW→skip_back, FWD→skip_fwd, <SKIP→skip_previous,
// SKIP>→skip_next. Any other value falls back to "pause" on the host.
static const char *const kActions[] = {"UN/PAUSE", "REW", "FWD", "<SKIP", "SKIP>"};
static constexpr int kActionCount = sizeof(kActions) / sizeof(kActions[0]);
static int s_actionIndex = 0;

// ── Control-card flash timer (drives g_anim_control_bg back to base) ────────
static uint32_t s_controlFlashUntil = 0;
static bool s_controlFlashActive = false;
static bool s_actionTransitionActive = false;

static void startControlFlash(uint32_t colour, uint32_t durationMs)
{
  g_anim_control_bg = colour;
  s_controlFlashUntil = millis() + durationMs;
  s_controlFlashActive = true;
}

static void updateControlFlash()
{
  if (s_controlFlashActive && millis() >= s_controlFlashUntil)
  {
    s_controlFlashActive = false;
    g_anim_control_bg = COL_CONTROL_BASE;
  }
}

// ── Backlight idle dimming ─────────────────────────────────────────────────
// The LCD backlight is the single largest power draw on this hardware, and it
// has no idle handling by default. Dim (not fully off, so the screen stays
// glanceable) after a period with no button press; any press restores full
// brightness instantly via markActivity().
static constexpr uint8_t BACKLIGHT_FULL = 200;       // normal brightness (0-255)
static constexpr uint8_t BACKLIGHT_DIM = 20;         // dimmed brightness while idle
static constexpr uint32_t BACKLIGHT_IDLE_MS = 20000; // dim after 20 s of no button press
static uint32_t s_lastActivityMs = 0;
static bool s_backlightDimmed = false;

static void markActivity()
{
  s_lastActivityMs = millis();
  if (s_backlightDimmed)
  {
    M5.Lcd.setBrightness(BACKLIGHT_FULL);
    s_backlightDimmed = false;
  }
}

static void updateBacklightIdle()
{
  if (!s_backlightDimmed && millis() - s_lastActivityMs >= BACKLIGHT_IDLE_MS)
  {
    M5.Lcd.setBrightness(BACKLIGHT_DIM);
    s_backlightDimmed = true;
  }
}

// ── Control button animation (LVGL transform style) ─────────────────────────
// Drives the control lozenge purely through LVGL's transform_translate_x /
// transform_scale_x/y style properties instead of raw x/y/width/height
// geometry. Each setter wraps the underlying 3-argument LVGL style API
// (obj, value, selector) in a 2-argument (var, value) function so it matches
// lv_anim_exec_xcb_t's signature exactly — passing an LVGL setter straight to
// lv_anim_set_exec_cb() is what caused the original transform-related crash.
static void setCardTranslateX(void *var, int32_t v)
{
  // Note: LVGL 9 dropped the "transform_" prefix from translate_x/translate_y
  // (unlike transform_scale_x/y, transform_rotation, etc.), so the setter is
  // lv_obj_set_style_translate_x(), not lv_obj_set_style_transform_translate_x().
  lv_obj_set_style_translate_x(static_cast<lv_obj_t *>(var), v, 0);
}

static void setCardScale(void *var, int32_t v)
{
  lv_obj_t *obj = static_cast<lv_obj_t *>(var);
  lv_obj_set_style_transform_scale_x(obj, v, 0);
  lv_obj_set_style_transform_scale_y(obj, v, 0);
}

static void resetCardXform(lv_obj_t *card)
{
  setCardTranslateX(card, 0);
  setCardScale(card, LV_SCALE_NONE);
}

// Button A / activate: a quick shrink-and-spring-back scale pulse on the
// currently active card.
static void animateLozenge(int32_t targetScalePct, uint32_t durationMs)
{
  int32_t targetScale = LV_SCALE_NONE * targetScalePct / 100;
  lv_anim_t anim;
  lv_anim_init(&anim);
  lv_anim_set_var(&anim, g_card_control);
  lv_anim_set_values(&anim, LV_SCALE_NONE, targetScale);
  lv_anim_set_time(&anim, durationMs);
  lv_anim_set_exec_cb(&anim, setCardScale);
  lv_anim_set_path_cb(&anim, lv_anim_path_overshoot);
  lv_anim_set_completed_cb(&anim, [](lv_anim_t *a)
                           { setCardScale(a->var, LV_SCALE_NONE); });
  lv_anim_start(&anim);
}

// Button B / cycle: the outgoing card translates left off-screen while
// fading out; the incoming card translates in from the right while fading
// in. Both cards keep a fixed underlying layout position (5, 68) — only
// translate_x moves them on screen.
//
// Deliberately translate-only (no scale here): LVGL's software renderer has
// to render a transform_scale'd object into an offscreen "layer" buffer
// before compositing it, and doing that for *two* overlapping cards at once
// — exactly what happens mid-slide, when one is half off-screen and the
// other half on — doubles the simultaneous layer memory pressure and
// crashed on this hardware. translate_x alone is a cheap coordinate offset
// with no layer allocation, so it's safe to animate on both cards at once.
// Scale is still used for the single-card press pulse in animateLozenge().
static void setControlSlide(void *var, int32_t progress)
{
  lv_obj_t *card = static_cast<lv_obj_t *>(var);
  if (card == g_card_control)
  {
    int32_t translate = -SCR_W * progress / 100;
    setCardTranslateX(card, translate);
    lv_obj_set_style_opa(g_lbl_control, (lv_opa_t)(255 - 255 * progress / 100), 0);
  }
  else
  {
    int32_t translate = SCR_W - SCR_W * progress / 100;
    setCardTranslateX(card, translate);
    lv_obj_set_style_opa(g_lbl_control_next, (lv_opa_t)(255 * progress / 100), 0);
  }
}

static void finishControlSlide(lv_anim_t *anim)
{
  if (anim->var != g_card_control_next)
    return;

  lv_obj_t *oldCard = g_card_control;
  lv_obj_t *oldLabel = g_lbl_control;
  g_card_control = g_card_control_next;
  g_lbl_control = g_lbl_control_next;
  g_card_control_next = oldCard;
  g_lbl_control_next = oldLabel;

  lv_obj_set_style_opa(g_card_control, LV_OPA_COVER, 0);
  resetCardXform(g_card_control);
  lv_obj_set_style_opa(g_lbl_control, LV_OPA_COVER, 0);
  lv_obj_set_style_opa(g_card_control_next, LV_OPA_TRANSP, 0);
  resetCardXform(g_card_control_next);
  lv_obj_set_style_opa(g_lbl_control_next, LV_OPA_TRANSP, 0);
  s_actionTransitionActive = false;
}

static void animateControlSlide()
{
  s_actionTransitionActive = true;
  lv_obj_set_style_opa(g_card_control, LV_OPA_COVER, 0);
  lv_obj_set_style_opa(g_card_control_next, LV_OPA_COVER, 0);
  lv_obj_set_style_opa(g_lbl_control, LV_OPA_COVER, 0);
  lv_obj_set_style_opa(g_lbl_control_next, LV_OPA_TRANSP, 0);
  resetCardXform(g_card_control);
  setCardTranslateX(g_card_control_next, SCR_W);

  lv_anim_t outgoing;
  lv_anim_init(&outgoing);
  lv_anim_set_var(&outgoing, g_card_control);
  lv_anim_set_values(&outgoing, 0, 100);
  lv_anim_set_time(&outgoing, 180);
  lv_anim_set_exec_cb(&outgoing, setControlSlide);
  lv_anim_set_path_cb(&outgoing, lv_anim_path_linear);
  lv_anim_start(&outgoing);

  lv_anim_t incoming;
  lv_anim_init(&incoming);
  lv_anim_set_var(&incoming, g_card_control_next);
  lv_anim_set_values(&incoming, 0, 100);
  lv_anim_set_time(&incoming, 180);
  lv_anim_set_exec_cb(&incoming, setControlSlide);
  lv_anim_set_path_cb(&incoming, lv_anim_path_linear);
  lv_anim_set_completed_cb(&incoming, finishControlSlide);
  lv_anim_start(&incoming);
}

// ── Remote event state (populated from ESP-NOW v2 "time" messages) ──────────
static char s_evtTime[8] = "--:--"; // event countdown string ("MM:SS")
static char s_sect[32] = "";        // section description (derived from section code)
static char s_sectCode[4] = "";     // section code from the packet ("sc")
static char s_clock[8] = "--:--";   // time of day ("HH:MM") when sc == "TD"
static char s_round[8] = "-";       // round number as text ("-" until started)
static char s_group[4] = "-";       // group letter
static bool s_noFly = false;
static int8_t s_lastRssi = 0; // RSSI of the most recently received packet

// Self-clocking countdown. Each "time" packet carries `rm` (remaining ms when
// the server built it); the display is driven from the local millis() clock
// between packets, so packet loss does not freeze it while running.
static bool s_run = false;      // false while the timer is paused
static int32_t s_st = 0;        // raw slot_time (s) from the last packet
static int32_t s_offset = 0;    // countdown offset added to the displayed time
static int32_t s_anchorRm = 0;  // remaining ms at anchor
static uint32_t s_anchorMs = 0; // local millis() at anchor

// Map section code (get_serial_code(), as sent in "sc") to display text.
static const char *sectionText(const char *code)
{
  if (strcmp(code, "PT") == 0)
    return "Preparation Time";
  if (strcmp(code, "TT") == 0)
    return "Test Flying Time";
  if (strcmp(code, "NF") == 0)
    return "No Fly Time";
  if (strcmp(code, "WT") == 0)
    return "Working Time";
  if (strcmp(code, "LT") == 0)
    return "Landing Window";
  if (strcmp(code, "WA") == 0)
    return "Waiting for next group";
  if (strcmp(code, "AN") == 0)
    return "Announcement in progress";
  if (strcmp(code, "TD") == 0)
    return "Actual Time HH:MM";
  return "";
}

// ── Battery reading cache ─────────────────────────────────────────────────────

static uint32_t battColorForLevel(int levelPct)
{
  if (levelPct >= 70)
    return COL_GOOD;
  if (levelPct >= 35)
    return COL_MID;
  return COL_BAD;
}

static uint32_t rssiColorForDbm(int8_t rssi)
{
  if (rssi > -60)
    return COL_GOOD;
  if (rssi > -85)
    return COL_MID;
  return COL_BAD;
}

// ── LVGL → M5GFX display flush callback ──────────────────────────────────────

static void lvgl_flush_cb(lv_display_t *disp, const lv_area_t *area, uint8_t *px_map)
{
  uint16_t w = (uint16_t)(area->x2 - area->x1 + 1);
  uint16_t h = (uint16_t)(area->y2 - area->y1 + 1);
  M5.Lcd.startWrite();
  M5.Lcd.setAddrWindow(area->x1, area->y1, w, h);
  M5.Lcd.pushPixels((uint16_t *)px_map, (uint32_t)(w * h), true);
  M5.Lcd.endWrite();
  lv_display_flush_ready(disp);
}

// ── LVGL UI update helpers ────────────────────────────────────────────────────

static void uiUpdateStatus()
{
  lv_label_set_text(g_lbl_round, s_round);
  lv_label_set_text(g_lbl_group, s_group);
  g_anim_status_bg = s_noFly ? COL_NOFLY : COL_FLY;
}

static void uiUpdateSection()
{
  const char *sectionText = s_sect[0] ? s_sect : "----";
  // set_text() restarts LVGL's scroll animation, so only call it when the
  // incoming section value differs from the text already being displayed.
  if (strcmp(lv_label_get_text(g_lbl_section), sectionText) != 0)
    lv_label_set_text(g_lbl_section, sectionText);
}

// Recompute the countdown string from the local clock and push it to the
// display only when it changes. Uses the same rule as Player.update() on the
// server: slot = ceil(remaining / 1000).
static void updateClockDisplay()
{
  char buf[8];
  if (strcmp(s_sectCode, "TD") == 0)
  {
    // Time-of-day mode is not a countdown: show the server's HH:MM as sent.
    snprintf(buf, sizeof(buf), "%s", s_clock);
  }
  else if (strcmp(s_sectCode, "AN") == 0)
  {
    snprintf(buf, sizeof(buf), "--:--");
  }
  else
  {
    int32_t slot = s_st;
    if (s_run)
    {
      int32_t remaining = s_anchorRm - (int32_t)(millis() - s_anchorMs);
      if (remaining < 0)
        remaining = 0;
      slot = (remaining + 999) / 1000;
    }
    int32_t t = slot + s_offset;
    if (t < 0)
      t = 0;
    int32_t mins = t / 60;
    if (mins > 99)
      mins = 99;
    snprintf(buf, sizeof(buf), "%02d:%02d", (int)mins, (int)(t % 60));
  }

  if (strcmp(buf, s_evtTime) != 0)
  {
    strncpy(s_evtTime, buf, sizeof(s_evtTime) - 1);
    lv_label_set_text(g_lbl_bigtime, s_evtTime);
  }
}

static void uiUpdateControl()
{
  lv_label_set_text(g_lbl_control, kActions[s_actionIndex]);
}

static void uiUpdateBattery()
{
  int32_t levelPct = M5.Power.getBatteryLevel();
  if (levelPct < 0)
    levelPct = 0;
  char buf[8];
  snprintf(buf, sizeof(buf), "%d%%", (int)levelPct);
  lv_label_set_text(g_lbl_batt, buf);
  g_anim_batt_bg = battColorForLevel((int)levelPct);
}

static void uiUpdateRssi()
{
  g_anim_rssi_bg = rssiColorForDbm(s_lastRssi);
}

// ── Create all LVGL widgets (called once from setup) ─────────────────────────

static void createWidgets()
{
  lv_obj_t *scr = lv_screen_active();
  lv_obj_set_style_bg_color(scr, lv_color_black(), 0);
  lv_obj_set_style_bg_opa(scr, LV_OPA_COVER, 0);
  lv_obj_clear_flag(scr, LV_OBJ_FLAG_SCROLLABLE);

  // ── Status card ── y=0, h=50 ──────────────────────────────────────────────
  g_card_status = lv_obj_create(scr);
  lv_obj_set_pos(g_card_status, 0, 0);
  lv_obj_set_size(g_card_status, SCR_W, 50);
  lv_obj_set_style_border_width(g_card_status, 0, 0);
  lv_obj_set_style_radius(g_card_status, 0, 0);
  lv_obj_set_style_pad_all(g_card_status, 0, 0);
  lv_obj_set_style_bg_color(g_card_status, lv_color_hex(COL_FLY), 0);
  lv_obj_set_style_bg_opa(g_card_status, LV_OPA_COVER, 0);
  lv_obj_clear_flag(g_card_status, LV_OBJ_FLAG_SCROLLABLE);

  g_lbl_tagR = lv_label_create(g_card_status);
  lv_obj_set_pos(g_lbl_tagR, 6, 14);
  lv_obj_set_style_text_font(g_lbl_tagR, &lv_font_montserrat_18, 0);
  lv_obj_set_style_text_color(g_lbl_tagR, lv_color_black(), 0);
  lv_obj_set_style_bg_opa(g_lbl_tagR, LV_OPA_TRANSP, 0);
  lv_label_set_text(g_lbl_tagR, "R");

  g_lbl_round = lv_label_create(g_card_status);
  lv_obj_set_pos(g_lbl_round, 22, 8);
  lv_obj_set_size(g_lbl_round, 38, 35);
  lv_obj_set_style_text_font(g_lbl_round, &lv_font_montserrat_28, 0);
  lv_obj_set_style_text_color(g_lbl_round, lv_color_black(), 0);
  lv_obj_set_style_bg_opa(g_lbl_round, LV_OPA_TRANSP, 0);
  lv_obj_set_style_text_align(g_lbl_round, LV_TEXT_ALIGN_LEFT, 0);
  lv_label_set_text(g_lbl_round, "-");
  lv_label_set_long_mode(g_lbl_round, LV_LABEL_LONG_CLIP);

  g_lbl_tagG = lv_label_create(g_card_status);
  lv_obj_set_pos(g_lbl_tagG, 70, 14);
  lv_obj_set_style_text_font(g_lbl_tagG, &lv_font_montserrat_18, 0);
  lv_obj_set_style_text_color(g_lbl_tagG, lv_color_black(), 0);
  lv_obj_set_style_bg_opa(g_lbl_tagG, LV_OPA_TRANSP, 0);
  lv_label_set_text(g_lbl_tagG, "G");

  g_lbl_group = lv_label_create(g_card_status);
  lv_obj_set_pos(g_lbl_group, 86, 8);
  lv_obj_set_size(g_lbl_group, 40, 35);
  lv_obj_set_style_text_font(g_lbl_group, &lv_font_montserrat_28, 0);
  lv_obj_set_style_text_color(g_lbl_group, lv_color_black(), 0);
  lv_obj_set_style_bg_opa(g_lbl_group, LV_OPA_TRANSP, 0);
  lv_obj_set_style_text_align(g_lbl_group, LV_TEXT_ALIGN_LEFT, 0);
  lv_label_set_text(g_lbl_group, "-");
  lv_label_set_long_mode(g_lbl_group, LV_LABEL_LONG_CLIP);

  // ── Section text ── y=50, h=18 — auto-scroll marquee for long descriptions ──
  g_lbl_section = lv_label_create(scr);
  lv_obj_set_pos(g_lbl_section, 4, 50);
  lv_obj_set_size(g_lbl_section, SCR_W - 8, 16);
  lv_obj_set_style_text_font(g_lbl_section, &lv_font_montserrat_14, 0);
  lv_obj_set_style_text_color(g_lbl_section, lv_color_white(), 0);
  lv_label_set_text(g_lbl_section, "----");
  lv_label_set_long_mode(g_lbl_section, LV_LABEL_LONG_SCROLL_CIRCULAR);

  // ── Control lozenge ── y=68, h=40 — current command, cycled with Button B ─
  // Both cards keep a fixed layout position/size; the cycle/press animations
  // move them purely through LVGL's transform style (translate_x, scale_x/y).
  g_card_control = lv_obj_create(scr);
  lv_obj_set_pos(g_card_control, 5, 68);
  lv_obj_set_size(g_card_control, SCR_W - 10, 40);
  lv_obj_set_style_border_width(g_card_control, 2, 0);
  lv_obj_set_style_border_color(g_card_control, lv_color_hex(0x1B4F72), 0);
  lv_obj_set_style_border_opa(g_card_control, LV_OPA_70, 0);
  lv_obj_set_style_radius(g_card_control, LV_RADIUS_CIRCLE, 0);
  lv_obj_set_style_pad_all(g_card_control, 0, 0);
  lv_obj_set_style_bg_color(g_card_control, lv_color_hex(COL_CONTROL_BASE), 0);
  lv_obj_set_style_bg_opa(g_card_control, LV_OPA_COVER, 0);
  lv_obj_clear_flag(g_card_control, LV_OBJ_FLAG_SCROLLABLE);
  // The scale/translate animations pivot around the card's own centre.
  lv_obj_set_style_transform_pivot_x(g_card_control, (SCR_W - 10) / 2, 0);
  lv_obj_set_style_transform_pivot_y(g_card_control, 20, 0);

  g_lbl_control = lv_label_create(g_card_control);
  lv_obj_set_size(g_lbl_control, SCR_W - 10, 32);
  lv_obj_align(g_lbl_control, LV_ALIGN_CENTER, 0, 0);
  lv_obj_set_style_text_font(g_lbl_control, &lv_font_montserrat_20, 0);
  lv_obj_set_style_text_color(g_lbl_control, lv_color_black(), 0);
  lv_obj_set_style_text_align(g_lbl_control, LV_TEXT_ALIGN_CENTER, 0);
  // LVGL positions the glyph line using the font's ascent, which leaves
  // noticeably more space below this font inside the 32 px label box.
  // Nudge the line down so the visible glyphs are centred in the lozenge.
  lv_obj_set_style_pad_top(g_lbl_control, 4, 0);
  lv_obj_set_style_bg_opa(g_lbl_control, LV_OPA_TRANSP, 0);
  lv_label_set_text(g_lbl_control, kActions[s_actionIndex]);

  // A second lozenge — same layout position, initially invisible — is used
  // for the horizontal action transition, driven by the same transform
  // properties as g_card_control.
  g_card_control_next = lv_obj_create(scr);
  lv_obj_set_pos(g_card_control_next, 5, 68);
  lv_obj_set_size(g_card_control_next, SCR_W - 10, 40);
  lv_obj_set_style_border_width(g_card_control_next, 2, 0);
  lv_obj_set_style_border_color(g_card_control_next, lv_color_hex(0x1B4F72), 0);
  lv_obj_set_style_border_opa(g_card_control_next, LV_OPA_70, 0);
  lv_obj_set_style_radius(g_card_control_next, LV_RADIUS_CIRCLE, 0);
  lv_obj_set_style_pad_all(g_card_control_next, 0, 0);
  lv_obj_set_style_bg_color(g_card_control_next, lv_color_hex(COL_CONTROL_BASE), 0);
  lv_obj_set_style_bg_opa(g_card_control_next, LV_OPA_COVER, 0);
  lv_obj_set_style_opa(g_card_control_next, LV_OPA_TRANSP, 0);
  lv_obj_clear_flag(g_card_control_next, LV_OBJ_FLAG_SCROLLABLE);
  lv_obj_set_style_transform_pivot_x(g_card_control_next, (SCR_W - 10) / 2, 0);
  lv_obj_set_style_transform_pivot_y(g_card_control_next, 20, 0);

  g_lbl_control_next = lv_label_create(g_card_control_next);
  lv_obj_set_size(g_lbl_control_next, SCR_W - 10, 32);
  lv_obj_align(g_lbl_control_next, LV_ALIGN_CENTER, 0, 0);
  lv_obj_set_style_text_font(g_lbl_control_next, &lv_font_montserrat_20, 0);
  lv_obj_set_style_text_color(g_lbl_control_next, lv_color_black(), 0);
  lv_obj_set_style_text_align(g_lbl_control_next, LV_TEXT_ALIGN_CENTER, 0);
  lv_obj_set_style_pad_top(g_lbl_control_next, 4, 0);
  lv_obj_set_style_bg_opa(g_lbl_control_next, LV_OPA_TRANSP, 0);
  lv_obj_set_style_opa(g_lbl_control_next, LV_OPA_TRANSP, 0);
  lv_label_set_text(g_lbl_control_next, kActions[s_actionIndex]);

  // ── Divider line ── y=109 ─────────────────────────────────────────────────
  lv_obj_t *divider = lv_obj_create(scr);
  lv_obj_set_pos(divider, 0, 109);
  lv_obj_set_size(divider, SCR_W, 1);
  lv_obj_set_style_bg_color(divider, lv_color_hex(0x444444), 0);
  lv_obj_set_style_bg_opa(divider, LV_OPA_COVER, 0);
  lv_obj_set_style_border_width(divider, 0, 0);
  lv_obj_set_style_radius(divider, 0, 0);
  lv_obj_set_style_pad_all(divider, 0, 0);
  lv_obj_clear_flag(divider, LV_OBJ_FLAG_SCROLLABLE);

  // ── Event countdown ── y=114, h=72 — 7-segment font, same as pandora.cpp ─
  g_lbl_bigtime = lv_label_create(scr);
  lv_obj_set_pos(g_lbl_bigtime, 0, 114);
  lv_obj_set_size(g_lbl_bigtime, SCR_W, 72);
  lv_obj_set_style_text_font(g_lbl_bigtime, &seven_segment_65, 0);
  lv_obj_set_style_text_color(g_lbl_bigtime, lv_color_white(), 0);
  lv_obj_set_style_text_align(g_lbl_bigtime, LV_TEXT_ALIGN_CENTER, 0);
  lv_obj_set_style_pad_top(g_lbl_bigtime, (72 - 55) / 2, 0);
  lv_label_set_text(g_lbl_bigtime, "--:--");

  // ── Bottom bar ── y=192 — battery badge (left) + RSSI dot (right) ──────────
  g_lbl_batt = lv_label_create(scr);
  lv_obj_set_pos(g_lbl_batt, 6, 200);
  lv_obj_set_size(g_lbl_batt, 60, 26);
  lv_obj_set_style_text_font(g_lbl_batt, &lv_font_montserrat_16, 0);
  lv_obj_set_style_text_color(g_lbl_batt, lv_color_black(), 0);
  lv_obj_set_style_text_align(g_lbl_batt, LV_TEXT_ALIGN_CENTER, 0);
  // Compensate for the font's line metrics so the percentage is visually
  // centred rather than sitting high in the badge.
  lv_obj_set_style_pad_top(g_lbl_batt, 3, 0);
  lv_obj_set_style_bg_color(g_lbl_batt, lv_color_hex(COL_GOOD), 0);
  lv_obj_set_style_bg_opa(g_lbl_batt, LV_OPA_COVER, 0);
  lv_obj_set_style_radius(g_lbl_batt, 4, 0);
  lv_label_set_text(g_lbl_batt, "--%");

  g_circle_rssi = lv_obj_create(scr);
  lv_obj_set_size(g_circle_rssi, 26, 26);
  lv_obj_set_pos(g_circle_rssi, SCR_W - 32, 200);
  lv_obj_set_style_radius(g_circle_rssi, LV_RADIUS_CIRCLE, 0);
  lv_obj_set_style_border_width(g_circle_rssi, 0, 0);
  lv_obj_set_style_bg_color(g_circle_rssi, lv_color_hex(0x555555), 0);
  lv_obj_set_style_bg_opa(g_circle_rssi, LV_OPA_COVER, 0);
  lv_obj_clear_flag(g_circle_rssi, LV_OBJ_FLAG_SCROLLABLE);

  // Initialise animation objects
  g_anim_status_bg.duration = 0.3f;
  g_anim_status_bg.begin();
  g_anim_status_bg = COL_FLY;

  g_anim_control_bg.duration = 0.25f;
  g_anim_control_bg.begin();
  g_anim_control_bg = COL_CONTROL_BASE;

  g_anim_batt_bg.duration = 0.5f;
  g_anim_batt_bg.begin();
  g_anim_batt_bg = 0x555555;

  g_anim_rssi_bg.duration = 0.5f;
  g_anim_rssi_bg.begin();
  g_anim_rssi_bg = 0x555555;
}

// ── Remote button actions ─────────────────────────────────────────────────────

static void cycleAction()
{
  markActivity();

  if (s_actionTransitionActive)
    return;

  s_actionIndex = (s_actionIndex + 1) % kActionCount;
  lv_label_set_text(g_lbl_control_next, kActions[s_actionIndex]);
  animateControlSlide();
  startControlFlash(COL_CONTROL_CYCLE, 180);
  beepCycle();
}

static void doAction()
{
  markActivity();

  JsonDocument doc;
  doc["command"] = kActions[s_actionIndex];
  char buf[64];
  size_t len = serializeJson(doc, buf, sizeof(buf));

  esp_err_t result = esp_now_send(s_broadcastAddr, (const uint8_t *)buf, len);
  if (result != ESP_OK)
    Serial.printf("esp_now_send failed: %d\r\n", (int)result);

  if (!s_actionTransitionActive)
    animateLozenge(80, 120);
  startControlFlash(COL_CONTROL_SEND, 220);
  beepSend();
}

// ── ESP-NOW receive callback (ESP32 Arduino core 3.x / esp-idf 5.x) ──────────

void onDataRecv(const esp_now_recv_info_t *recv_info,
                const uint8_t *incomingData, int len)
{
  static uint8_t lastData[MAX_PACKET_LEN];
  static int lastLen = 0;
  int copyLen = min(len, MAX_PACKET_LEN - 1);
  if (copyLen == lastLen && memcmp(incomingData, lastData, copyLen) == 0)
    return;
  lastLen = copyLen;
  memcpy(lastData, incomingData, copyLen);

  if (!s_recvQueue)
    return;

  RecvPacket pkt;
  pkt.len = copyLen;
  memcpy(pkt.data, incomingData, pkt.len);
  pkt.data[pkt.len] = '\0';
  pkt.rssi = (recv_info && recv_info->rx_ctrl) ? recv_info->rx_ctrl->rssi : 0;
  pkt.rxMs = millis();
  xQueueSend(s_recvQueue, &pkt, 0); // non-blocking; drop if queue is full
}

// ── ESP-NOW send callback (debug logging only) ───────────────────────────────

void onDataSent(const uint8_t *mac_addr, esp_now_send_status_t status)
{
  Serial.printf("Send status: %s\r\n", status == ESP_NOW_SEND_SUCCESS ? "OK" : "FAIL");
}

// ── ESP-NOW message handler ───────────────────────────────────────────────────

// v2 "time" payload keys:
//   st raw slot_time (s) | rm remaining ms at build | run false when paused
//   of countdown offset  | nf no-fly | sc section code | sl section length (s)
//   r round | g group letter | f flight number | tn task name
static void handleTime(JsonObjectConst data, uint32_t rxMs)
{
  const char *sc = data["sc"] | "";
  if (strcmp(sc, "TD") == 0)
  {
    // Time of day (event not running): no round/group/countdown fields.
    const char *hm = data["hm"] | "--:--";
    bool statusChanged = (strcmp(s_round, "-") != 0) || (strcmp(s_group, "-") != 0) || s_noFly;
    strncpy(s_sectCode, sc, sizeof(s_sectCode) - 1);
    strncpy(s_sect, sectionText(sc), sizeof(s_sect) - 1);
    strncpy(s_clock, hm, sizeof(s_clock) - 1);
    strcpy(s_round, "-");
    strcpy(s_group, "-");
    s_noFly = false;
    s_run = false;
    uiUpdateSection();
    updateClockDisplay();
    if (statusChanged)
      uiUpdateStatus();
    return;
  }

  bool noFly = data["nf"] | false;
  bool run = data["run"] | false;
  int32_t st = data["st"] | 0;
  int32_t rm = data["rm"] | (st * 1000);
  int32_t of = data["of"] | 0;

  JsonVariantConst rNumV = data["r"];
  char roundBuf[8];
  if (rNumV.is<int>())
    snprintf(roundBuf, sizeof(roundBuf), "%d", rNumV.as<int>());
  else
    snprintf(roundBuf, sizeof(roundBuf), "%s", rNumV.as<const char *>() ? rNumV.as<const char *>() : "-");

  const char *groupLet = data["g"] | "-";

  bool statusChanged = (strcmp(roundBuf, s_round) != 0) ||
                       (strcmp(groupLet, s_group) != 0) ||
                       (noFly != s_noFly);

  strncpy(s_sectCode, sc, sizeof(s_sectCode) - 1);
  strncpy(s_sect, sectionText(sc), sizeof(s_sect) - 1);
  strncpy(s_round, roundBuf, sizeof(s_round) - 1);
  strncpy(s_group, groupLet, sizeof(s_group) - 1);
  s_noFly = noFly;

  // Re-anchor the local clock. Applies skips/jumps immediately (no interpolation).
  s_run = run;
  s_st = st;
  s_offset = of;
  s_anchorRm = rm;
  s_anchorMs = rxMs;

  uiUpdateSection();
  updateClockDisplay();

  if (statusChanged)
    uiUpdateStatus();
}

// ── Arduino lifecycle ─────────────────────────────────────────────────────────

void setup()
{
  // Disable onboard peripherals this sketch never touches (IMU, mic, RTC) so
  // M5.begin() doesn't power/poll them — a small but free power saving.
  auto cfg = M5.config();
  cfg.internal_imu = false;
  cfg.internal_mic = false;
  cfg.internal_rtc = false;
  M5.begin(cfg);

  // Drop from the default 240 MHz — this sketch is UI + occasional ESP-NOW
  // traffic, not compute-heavy, and 80 MHz is the lowest ESP32 clock that
  // still supports stable Wi-Fi/ESP-NOW operation.
  setCpuFrequencyMhz(80);

  M5.Speaker.setVolume(110); // 110 avoids distortion

  // Portrait: 135 wide × 240 tall. Try rotation = 2 if display is upside-down.
  M5.Lcd.setRotation(0);

  Serial.begin(115200);

  // External Button 1 = do action, External Button 2 = cycle action.
  pinMode(EXT_BUTTON1_PIN, INPUT_PULLUP);
  pinMode(EXT_BUTTON2_PIN, INPUT_PULLUP);

  // ── smooth_ui_toolkit HAL ────────────────────────────────────────────────
  ui_hal::on_get_tick([]() -> uint32_t
                      { return millis(); });
  ui_hal::on_delay([](uint32_t ms)
                   { ::delay(ms); });

  // ── LVGL init ────────────────────────────────────────────────────────────
  lv_init();

  lv_display_t *disp = lv_display_create(SCR_W, SCR_H);
  lv_display_set_flush_cb(disp, lvgl_flush_cb);
  lv_display_set_buffers(disp, s_lvBuf1, nullptr,
                         sizeof(s_lvBuf1), LV_DISPLAY_RENDER_MODE_PARTIAL);

  // ── ESP-NOW ──────────────────────────────────────────────────────────────
  WiFi.mode(WIFI_STA);
  WiFi.disconnect();
  esp_wifi_set_channel(4, WIFI_SECOND_CHAN_NONE);

  s_recvQueue = xQueueCreate(RECV_QUEUE_LEN, sizeof(RecvPacket));

  if (esp_now_init() != ESP_OK)
  {
    M5.Lcd.fillScreen(TFT_BLACK);
    M5.Lcd.setTextSize(2);
    M5.Lcd.setTextColor(TFT_RED, TFT_BLACK);
    M5.Lcd.setCursor(10, 100);
    M5.Lcd.print("ESP-NOW");
    M5.Lcd.setCursor(10, 118);
    M5.Lcd.print("INIT FAIL");
    return;
  }

  esp_now_register_recv_cb(onDataRecv);
  esp_now_register_send_cb(onDataSent);

  // Register the broadcast peer so esp_now_send() to FF:FF:FF:FF:FF:FF succeeds.
  esp_now_peer_info_t peer = {};
  memcpy(peer.peer_addr, s_broadcastAddr, 6);
  peer.channel = 4;
  peer.ifidx = WIFI_IF_STA;
  peer.encrypt = false;
  if (!esp_now_is_peer_exist(s_broadcastAddr))
    esp_now_add_peer(&peer);

  // ── LVGL splash ──────────────────────────────────────────────────────────
  {
    lv_obj_t *splash_lbl = lv_label_create(lv_screen_active());
    lv_obj_set_style_text_font(splash_lbl, &lv_font_montserrat_28, 0);
    lv_obj_set_style_text_color(splash_lbl, lv_color_hex(COL_CONTROL_SEND), 0);
    lv_label_set_text(splash_lbl, "F3K");
    lv_obj_align(splash_lbl, LV_ALIGN_CENTER, 0, -14);

    lv_obj_t *splash_sub = lv_label_create(lv_screen_active());
    lv_obj_set_style_text_font(splash_sub, &lv_font_unscii_16, 0);
    lv_obj_set_style_text_color(splash_sub, lv_color_hex(0x666666), 0);
    lv_label_set_text(splash_sub, "Remote");
    lv_obj_align(splash_sub, LV_ALIGN_CENTER, 0, 18);

    uint32_t t0 = millis();
    while (millis() - t0 < 800)
    {
      lv_tick_inc(5);
      lv_timer_handler();
      ::delay(5);
    }
    lv_obj_clean(lv_screen_active());
  }

  // ── Create main UI ───────────────────────────────────────────────────────
  createWidgets();
  uiUpdateStatus();
  uiUpdateBattery();
  uiUpdateRssi();
  M5.Lcd.setBrightness(BACKLIGHT_FULL);
  s_lastActivityMs = millis();
}

void loop()
{
  M5.update();
  updateToneSeq();

  unsigned long now = millis();

  // ── LVGL tick + handler ───────────────────────────────────────────────────
  static unsigned long s_lastLvTick = 0;
  uint32_t elapsed = (uint32_t)(now - s_lastLvTick);
  if (elapsed > 0)
  {
    lv_tick_inc(elapsed);
    s_lastLvTick = now;
  }
  lv_timer_handler();

  // ── smooth_ui_toolkit animation pump ─────────────────────────────────────
  updateControlFlash();
  updateBacklightIdle();
  g_anim_status_bg.update();
  g_anim_control_bg.update();
  g_anim_batt_bg.update();
  g_anim_rssi_bg.update();

  lv_obj_set_style_bg_color(g_card_status, lv_color_hex(g_anim_status_bg.toHex()), 0);
  lv_obj_set_style_bg_color(g_card_control, lv_color_hex(g_anim_control_bg.toHex()), 0);
  lv_obj_set_style_bg_color(g_card_control_next, lv_color_hex(g_anim_control_bg.toHex()), 0);
  lv_obj_set_style_bg_color(g_lbl_batt, lv_color_hex(g_anim_batt_bg.toHex()), 0);
  lv_obj_set_style_bg_color(g_circle_rssi, lv_color_hex(g_anim_rssi_bg.toHex()), 0);

  // ── Buttons ────────────────────────────────────────────────────────────────
  if (M5.BtnA.wasClicked())
    doAction();
  if (M5.BtnB.wasClicked())
    cycleAction();

  // ── External buttons ──────────────────────────────────────────────────────
  // Buttons are active-low. Trigger once on the debounced press edge so a
  // held button does not repeatedly send commands or cycle the selection.
  {
    static bool button1Pressed = false;
    static bool button2Pressed = false;
    static unsigned long button1EdgeMs = 0;
    static unsigned long button2EdgeMs = 0;

    bool button1Now = digitalRead(EXT_BUTTON1_PIN) == LOW;
    bool button2Now = digitalRead(EXT_BUTTON2_PIN) == LOW;

    if (button1Now != button1Pressed &&
        now - button1EdgeMs >= EXT_BUTTON_DEBOUNCE_MS)
    {
      button1EdgeMs = now;
      button1Pressed = button1Now;
      if (button1Now)
        doAction();
    }

    if (button2Now != button2Pressed &&
        now - button2EdgeMs >= EXT_BUTTON_DEBOUNCE_MS)
    {
      button2EdgeMs = now;
      button2Pressed = button2Now;
      if (button2Now)
        cycleAction();
    }
  }

  // ── Drain the ESP-NOW receive queue ───────────────────────────────────────
  RecvPacket pkt;
  while (s_recvQueue && xQueueReceive(s_recvQueue, &pkt, 0) == pdTRUE)
  {
    s_lastRssi = pkt.rssi;
    uiUpdateRssi();

    JsonDocument doc;
    DeserializationError err = deserializeJson(doc, pkt.data, pkt.len);
    if (err)
      continue;

    const char *msgType = doc["t"] | "";
    JsonVariant payload = doc["d"];

    if (strcmp(msgType, "time") == 0)
      handleTime(payload.as<JsonObjectConst>(), pkt.rxMs);
    // p_defs / p_list packets are not used by the remote.

    yield(); // allow FreeRTOS scheduler to run between packets
  }

  // ── Self-clocked countdown (driven by local millis(), not packet arrival) ──
  static unsigned long lastClockMs = 0;
  if (now - lastClockMs >= 50UL)
  {
    lastClockMs = now;
    updateClockDisplay();
  }

  // ── Periodic battery refresh (every 2 s) ──────────────────────────────────
  static unsigned long lastBattMs = 0;
  if (now - lastBattMs >= 2000UL)
  {
    lastBattMs = now;
    uiUpdateBattery();
  }

  // Yield to FreeRTOS every iteration instead of busy-spinning flat out. 1 ms
  // is far faster than anything this loop needs (60 fps redraw, 50 ms button
  // debounce), but it lets the idle task run and the CPU enter automatic
  // light-sleep between iterations instead of always being at 100% load.
  delay(1);
}
