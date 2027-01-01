/**
 * lv_conf.h — LVGL v9 configuration for M5StickC Plus2 (135 × 240 portrait)
 *
 * Place this file in the same directory as pandora.cpp (the sketch folder).
 * Arduino IDE will find it automatically when building.
 *
 * Only the settings that differ from the template defaults are enabled here;
 * everything else keeps its template-default value.
 */

#if 1 /*Set it to "1" to enable the content of the file*/

#ifndef LV_CONF_H
#define LV_CONF_H

/* Note: <stdint.h> is intentionally omitted here.
 * LVGL assembly files include lv_conf.h; feeding stdint.h into the assembler
 * causes "unknown opcode 'typedef'" errors.  LVGL's own C headers include
 * stdint.h before any of our config macros are consumed. */

/* ── Colour depth ──────────────────────────────────────────────────────────── */
/* M5GFX outputs RGB565 (16-bit); match LVGL to avoid any conversion overhead. */
#define LV_COLOR_DEPTH 16

/* ── Memory ────────────────────────────────────────────────────────────────── */
/* Internal memory pool used by LVGL for its own allocations (widgets, etc.).  */
/* 48 KB is comfortable for this single-screen app; reduce if build fails.     */
#define LV_MEM_SIZE (48 * 1024U)

/* ── Tick source ───────────────────────────────────────────────────────────── */
/* We call lv_tick_inc() manually in loop(), so no custom tick source needed.  */
#define LV_TICK_CUSTOM 0

/* ── Display ───────────────────────────────────────────────────────────────── */
#define LV_HOR_RES_MAX 135
#define LV_VER_RES_MAX 240

/* ── Font ──────────────────────────────────────────────────────────────────── */
/* Enable the built-in Montserrat fonts we will use.                           */
#define LV_FONT_MONTSERRAT_12 0 /* replaced by montserrat_14 */
#define LV_FONT_MONTSERRAT_14 1
#define LV_FONT_MONTSERRAT_16 1
#define LV_FONT_MONTSERRAT_18 1
#define LV_FONT_MONTSERRAT_20 1
#define LV_FONT_MONTSERRAT_28 1

/* Built-in monospace fonts */
#define LV_FONT_UNSCII_8 0
#define LV_FONT_UNSCII_16 1

/* Default font for labels that don't set one explicitly */
#define LV_FONT_DEFAULT &lv_font_montserrat_14

/* ── Widget enable ─────────────────────────────────────────────────────────── */
#define LV_USE_LABEL 1
#define LV_USE_LIST 1
#define LV_USE_TABLE 0
#define LV_USE_BTN 0
#define LV_USE_SLIDER 0
#define LV_USE_ARC 1 /* required by lv_spinner */
#define LV_USE_BAR 0
#define LV_USE_CHART 0
#define LV_USE_TEXTAREA 1 /* required by lv_spinbox */
#define LV_USE_CHECKBOX 0
#define LV_USE_DROPDOWN 0
#define LV_USE_ROLLER 0
#define LV_USE_SWITCH 0
#define LV_USE_KEYBOARD 0
#define LV_USE_MSGBOX 0
#define LV_USE_TABVIEW 0
#define LV_USE_TILEVIEW 0
#define LV_USE_WIN 0
#define LV_USE_SPAN 0
#define LV_USE_METER 0
#define LV_USE_CALENDAR 0
#define LV_USE_COLORWHEEL 0
#define LV_USE_LED 0
#define LV_USE_LINE 1 /* used for the divider */
#define LV_USE_IMG 0

/* ── Label scrolling ───────────────────────────────────────────────────────── */
/* Required for LV_LABEL_LONG_SCROLL (task-name marquee).                      */
#define LV_LABEL_LONG_TXT_HINT 1

/* ── Animation ─────────────────────────────────────────────────────────────── */
#define LV_USE_ANIMATION 1

/* ── Log ───────────────────────────────────────────────────────────────────── */
/* Disable LVGL logging in production builds to save flash.                    */
#define LV_USE_LOG 0

/* ── Performance ───────────────────────────────────────────────────────────── */
/* Partial rendering: LVGL only redraws dirty rectangles.                      */
#define LV_DRAW_BUF_STRIDE_ALIGN 1
#define LV_DRAW_BUF_ALIGN 4

#endif /* LV_CONF_H */
#endif /* "1" at the top */
