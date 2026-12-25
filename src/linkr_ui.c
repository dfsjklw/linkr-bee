/*
 * LVGL two-page screen for the Waveshare ESP32-C5-Touch-LCD-2.8 (240x320).
 *
 * Follows the "Engineer's Workbench" visual language from DESIGN.md:
 *   - dark neutral ladder (#05080d bench/terminal, #111822 panel, #18212e raised,
 *     #1c2330 inset, #242d3d / #33405a borders);
 *   - Signal Green (#3fc88a / #5fe0a6) as the single accent ("connected / go");
 *   - RX blue (#6aa6f5), warn amber (#f0b45e) and danger red (#ef6a68) only for
 *     their semantic roles;
 *   - Montserrat 14 for brand and action buttons, Montserrat 12 for chrome and
 *     two-column key-value cards, Consolas 10 / Tom Thumb 3x5 for the terminal.
 *
 * Both pages are full-screen containers toggled with LV_OBJ_FLAG_HIDDEN, not
 * tiles of an lv_tileview, so a swipe repaints only the incoming page. Every
 * decorative child clears CLICKABLE and SCROLLABLE so gestures always bubble
 * cleanly to the screen.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/atomic.h>
#include <zephyr/sys/util.h>

LOG_MODULE_REGISTER(linkr_ui, CONFIG_LOG_DEFAULT_LEVEL);

#if defined(CONFIG_LINKR_LCD) && defined(CONFIG_LVGL)

#include <lvgl.h>
#include <lvgl_zephyr.h>

#include <stdio.h>
#include <string.h>

#include "ble_security.h"
#include "ext_ram.h"
#include "linkr_bridge_stats.h"
#include "linkr_panel.h"
#include "linkr_terminal.h"
#include "linkr_touch.h"
#include "linkr_ui.h"

/* ---- Design tokens (from DESIGN.md) ---------------------------------- */

#define UI_BG_COLOR      0x05080DU /* bench-bg */
#define UI_TERM_BG       0x05080DU /* terminal-bg */
#define UI_PANEL_BG      0x111822U /* panel */
#define UI_RAISED_BG     0x18212EU /* panel-raised */
#define UI_INSET_BG      0x1C2330U /* panel-inset */
#define UI_BTN_PRESS_BG  0x232C3DU /* btn-hover */

#define UI_BORDER        0x242D3DU /* border */
#define UI_BORDER_STRONG 0x33405AU /* border-strong */

#define UI_TEXT          0xE8EEF6U /* text */
#define UI_TEXT_MUTED    0x9AA7B8U /* text-muted */
#define UI_TEXT_DIM      0x7C8A9EU /* text-placeholder */

#define UI_GREEN         0x3FC88AU /* signal-green */
#define UI_GREEN_BRIGHT  0x5FE0A6U /* signal-green-bright */
#define UI_INK_ON_GREEN  0x04160EU /* ink-on-green */

#define UI_RX_BLUE       0x6AA6F5U /* rx-blue / focus-blue */
#define UI_TX_AMBER      0xF0A868U /* tx-amber */
#define UI_WARN_AMBER    0xF0B45EU /* warn-amber */
#define UI_DANGER_RED    0xEF6A68U /* danger-red */

LV_FONT_DECLARE(lv_font_consola_10);
LV_FONT_DECLARE(lv_font_terminal_3x5);

#define UI_FONT_BODY      (&lv_font_montserrat_14)
#define UI_FONT_SMALL     (&lv_font_montserrat_12)
#define UI_TERM_FONT      (&lv_font_consola_10)
#define UI_TERM_FONT_WIDE (&lv_font_terminal_3x5)

/* ---- Status page geometry (240x320, 6 px rhythm) --------------------- */

#define UI_HEADER_H      28
#define UI_CARD_X        6
#define UI_CARD_W        228
#define UI_CARD_RADIUS   10
#define UI_ROW_PITCH     15

#define UI_CARD_H_2      104 /* 5 key-value rows (!WIFI) */
#define UI_CARD1_Y_2     34
#define UI_CARD2_Y_2     144

#define UI_CARD_H_3      70  /* 3 key-value rows (WIFI) */
#define UI_CARD1_Y_3     33
#define UI_CARD2_Y_3     107
#define UI_CARD3_Y_3     181

#define UI_FEEDBACK_X    6
#define UI_FEEDBACK_Y    254
#define UI_FEEDBACK_W    228
#define UI_FEEDBACK_H    20

#define UI_BTN_Y         280
#define UI_BTN_W         72
#define UI_BTN_H         34
#define UI_BTN_GAP       6

/* ---- Terminal page geometry ------------------------------------------ */

#define UI_TERM_BAR_H       22
#define UI_TERM_CARD_X      4
#define UI_TERM_CARD_Y      24
#define UI_TERM_CARD_W      232
#define UI_TERM_CARD_H      292
#define UI_TERM_X           6
#define UI_TERM_Y           26
#define UI_TERM_WIDTH       228
#define UI_TERM_PITCH       12

#define UI_TERM_CARD_X_WIDE 0
#define UI_TERM_CARD_Y_WIDE 22
#define UI_TERM_CARD_W_WIDE 240
#define UI_TERM_CARD_H_WIDE 298
#define UI_TERM_X_WIDE      0
#define UI_TERM_Y_WIDE      24
#define UI_TERM_WIDTH_WIDE  240
#define UI_TERM_PITCH_WIDE  6

/* ---- Unread dot animation -------------------------------------------- */

#define UI_DOT_SIZE          10
#define UI_DOT_PULSE_HALF_MS 500
#define UI_DOT_PULSE_REPEATS 4

enum dot_state {
	DOT_IDLE = 0,
	DOT_PULSE,
	DOT_SOLID,
};

/* ANSI 16-colour palette, tuned for the #05080d terminal canvas. */
static const uint32_t term_palette[16] = {
	0x000000, 0xEF6A68, 0x3FC88A, 0xF0B45E,
	0x3B8EEA, 0xBC6FC8, 0x29B8DB, 0xE8EEF6,
	0x64748B, 0xF48A88, 0x5FE0A6, 0xF5D07A,
	0x6AA6F5, 0xD68CE0, 0x5CCFE6, 0xFFFFFF,
};

static lv_obj_t *page_status_obj;
static lv_obj_t *page_term_obj;

static lv_obj_t *field_labels[LINKR_UI_FIELD_COUNT];
static enum linkr_ui_tone field_tones[LINKR_UI_FIELD_COUNT];

static lv_obj_t *status_pill;
static lv_obj_t *status_led;
static lv_obj_t *tri_label;
static lv_obj_t *unread_dot;

static lv_obj_t *feedback_bar;
static lv_obj_t *feedback_dot;
static lv_obj_t *feedback_label;
static enum linkr_ui_tone feedback_tone;

static lv_obj_t *pair_btn;
static lv_obj_t *pair_label;
static int32_t pair_countdown_s;
static lv_obj_t *grid_label;

static lv_obj_t *term_led;
static lv_obj_t *term_bar_left;
static lv_obj_t *term_bar_right;
static enum linkr_ui_tone term_right_tone;
static lv_obj_t *term_card;
static lv_obj_t *term_cont;
static lv_obj_t *term_canvas;

static const lv_font_t *term_font;
static uint8_t term_rows;
static uint8_t term_cols;
static lv_coord_t term_pitch;
static lv_coord_t term_line_h;
static lv_coord_t term_adv;
static uint16_t term_canvas_w;
static uint16_t term_canvas_h;
static uint8_t term_bpp;

/* RGB565 canvas for the whole terminal grid. Shared by both grids and placed
 * in PSRAM (.ext_ram.bss, auto-zeroed at boot by esp_psram.c).
 */
#define UI_TERM_CANVAS_W 240
#define UI_TERM_CANVAS_H 297
static uint16_t term_canvas_buf[UI_TERM_CANVAS_W * UI_TERM_CANVAS_H]
	LINKR_EXT_RAM_BSS __aligned(4);

static bool link_state[LINKR_UI_LINK_COUNT];
static atomic_t active_page;
static enum dot_state dot_state;

/* ---------------------------------------------------------------------- */
/* Color and pixel helpers                                                */
/* ---------------------------------------------------------------------- */

static uint32_t tone_color(enum linkr_ui_tone tone)
{
	switch (tone) {
	case LINKR_UI_TONE_MUTED:
		return UI_TEXT_MUTED;
	case LINKR_UI_TONE_OK:
		return UI_GREEN_BRIGHT;
	case LINKR_UI_TONE_RX:
		return UI_RX_BLUE;
	case LINKR_UI_TONE_WARN:
		return UI_WARN_AMBER;
	case LINKR_UI_TONE_DANGER:
		return UI_DANGER_RED;
	case LINKR_UI_TONE_NORMAL:
	default:
		return UI_TEXT;
	}
}

static uint32_t tone_dot_color(enum linkr_ui_tone tone)
{
	switch (tone) {
	case LINKR_UI_TONE_OK:
		return UI_GREEN;
	case LINKR_UI_TONE_RX:
		return UI_RX_BLUE;
	case LINKR_UI_TONE_WARN:
		return UI_WARN_AMBER;
	case LINKR_UI_TONE_DANGER:
		return UI_DANGER_RED;
	case LINKR_UI_TONE_MUTED:
	case LINKR_UI_TONE_NORMAL:
	default:
		return UI_TEXT_DIM;
	}
}

static void label_update_if_changed(lv_obj_t *label, const char *text)
{
	const char *cur = lv_label_get_text(label);

	if (cur == NULL || strcmp(cur, text) != 0) {
		lv_label_set_text(label, text);
	}
}

static uint16_t rgb565(uint32_t rgb)
{
	return (uint16_t)((((rgb >> 16) & 0xFFU) >> 3) << 11 |
			  (((rgb >> 8) & 0xFFU) >> 2) << 5 |
			  ((rgb & 0xFFU) >> 3));
}

static void fill565(uint16_t *fb, uint16_t fb_w, uint16_t fb_h,
		    int32_t x, int32_t y, int32_t w, int32_t h, uint16_t color)
{
	for (int32_t row = 0; row < h; row++) {
		int32_t py = y + row;

		if (py < 0 || py >= (int32_t)fb_h) {
			continue;
		}
		for (int32_t col = 0; col < w; col++) {
			int32_t px = x + col;

			if (px >= 0 && px < (int32_t)fb_w) {
				fb[(size_t)py * fb_w + px] = color;
			}
		}
	}
}

/* ---------------------------------------------------------------------- */
/* Small UI builders                                                      */
/* ---------------------------------------------------------------------- */

static lv_obj_t *ui_add_label(lv_obj_t *parent, const char *text, uint32_t color,
			      const lv_font_t *font, int32_t x, int32_t y)
{
	lv_obj_t *label = lv_label_create(parent);

	lv_label_set_text(label, text);
	lv_obj_set_style_text_color(label, lv_color_hex(color), 0);
	lv_obj_set_style_text_font(label, font, 0);
	lv_obj_set_pos(label, x, y);
	lv_obj_clear_flag(label, LV_OBJ_FLAG_CLICKABLE);
	return label;
}

static lv_obj_t *ui_add_dot(lv_obj_t *parent, int32_t x, int32_t y,
			    int32_t size, uint32_t color)
{
	lv_obj_t *dot = lv_obj_create(parent);

	lv_obj_remove_style_all(dot);
	lv_obj_set_pos(dot, x, y);
	lv_obj_set_size(dot, size, size);
	lv_obj_set_style_radius(dot, LV_RADIUS_CIRCLE, 0);
	lv_obj_set_style_bg_color(dot, lv_color_hex(color), 0);
	lv_obj_set_style_bg_opa(dot, LV_OPA_COVER, 0);
	lv_obj_clear_flag(dot, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
	return dot;
}

static lv_obj_t *ui_add_card(lv_obj_t *parent, int32_t x, int32_t y,
			     int32_t w, int32_t h, int32_t radius,
			     uint32_t bg, uint32_t border, int32_t border_w)
{
	lv_obj_t *card = lv_obj_create(parent);

	lv_obj_remove_style_all(card);
	lv_obj_set_pos(card, x, y);
	lv_obj_set_size(card, w, h);
	lv_obj_set_style_bg_color(card, lv_color_hex(bg), 0);
	lv_obj_set_style_bg_opa(card, LV_OPA_COVER, 0);
	lv_obj_set_style_radius(card, radius, 0);
	lv_obj_set_style_border_width(card, border_w, 0);
	lv_obj_set_style_border_color(card, lv_color_hex(border), 0);
	lv_obj_clear_flag(card, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
	return card;
}

static void ui_add_card_header(lv_obj_t *parent, int32_t card_y,
			       const char *title, const char *hint_right)
{
	lv_obj_t *divider;

	(void)ui_add_dot(parent, 14, card_y + 8, 6, UI_GREEN);
	(void)ui_add_label(parent, title, UI_TEXT_MUTED, UI_FONT_SMALL,
			   25, card_y + 4);

	if (hint_right != NULL) {
		lv_obj_t *hint = ui_add_label(parent, hint_right, UI_TEXT_DIM,
					      UI_FONT_SMALL, 150, card_y + 4);

		lv_obj_set_width(hint, 76);
		lv_obj_set_style_text_align(hint, LV_TEXT_ALIGN_RIGHT, 0);
	}

	divider = lv_obj_create(parent);
	lv_obj_remove_style_all(divider);
	lv_obj_set_pos(divider, 14, card_y + 21);
	lv_obj_set_size(divider, 212, 1);
	lv_obj_set_style_bg_color(divider, lv_color_hex(UI_BORDER), 0);
	lv_obj_set_style_bg_opa(divider, LV_OPA_COVER, 0);
	lv_obj_clear_flag(divider, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
}

static lv_obj_t *ui_add_kv_row(lv_obj_t *parent, int32_t card_y,
			       int32_t first_row_ofs, uint8_t row_idx,
			       const char *key)
{
	int32_t y = card_y + first_row_ofs + (int32_t)row_idx * UI_ROW_PITCH;
	lv_obj_t *val;

	(void)ui_add_label(parent, key, UI_TEXT_DIM, UI_FONT_SMALL, 14, y);
	val = ui_add_label(parent, "--", UI_TEXT, UI_FONT_SMALL, 60, y);
	lv_obj_set_width(val, 166);
	lv_obj_set_style_text_align(val, LV_TEXT_ALIGN_RIGHT, 0);
	lv_label_set_long_mode(val, LV_LABEL_LONG_CLIP);
	return val;
}

static lv_obj_t *ui_add_page(lv_obj_t *parent)
{
	lv_obj_t *page = lv_obj_create(parent);

	lv_obj_remove_style_all(page);
	lv_obj_set_size(page, 240, 320);
	lv_obj_set_pos(page, 0, 0);
	lv_obj_set_style_bg_color(page, lv_color_hex(UI_BG_COLOR), 0);
	lv_obj_set_style_bg_opa(page, LV_OPA_COVER, 0);
	/* Keep CLICKABLE so LVGL delivers swipe gestures to the page. */
	lv_obj_clear_flag(page, LV_OBJ_FLAG_SCROLLABLE);
	return page;
}

static lv_obj_t *ui_add_button(lv_obj_t *parent, const char *text, int32_t x,
			       int32_t y, int32_t w, int32_t h, bool primary,
			       lv_event_cb_t cb, lv_obj_t **label_out)
{
	lv_obj_t *btn = lv_button_create(parent);
	lv_obj_t *label;

	lv_obj_set_pos(btn, x, y);
	lv_obj_set_size(btn, w, h);
	lv_obj_set_style_radius(btn, 8, 0);
	lv_obj_set_style_bg_opa(btn, LV_OPA_COVER, 0);
	lv_obj_set_style_border_width(btn, 1, 0);
	lv_obj_set_style_shadow_width(btn, 0, 0);
	lv_obj_set_style_pad_all(btn, 0, 0);
	lv_obj_set_style_translate_y(btn, 1, LV_STATE_PRESSED);

	if (primary) {
		lv_obj_set_style_bg_color(btn, lv_color_hex(UI_GREEN), 0);
		lv_obj_set_style_border_color(btn, lv_color_hex(UI_GREEN), 0);
		lv_obj_set_style_text_color(btn, lv_color_hex(UI_INK_ON_GREEN), 0);
		lv_obj_set_style_bg_color(btn, lv_color_hex(UI_GREEN_BRIGHT),
					  LV_STATE_PRESSED);
		lv_obj_set_style_border_color(btn, lv_color_hex(UI_GREEN_BRIGHT),
					      LV_STATE_PRESSED);
	} else {
		lv_obj_set_style_bg_color(btn, lv_color_hex(UI_RAISED_BG), 0);
		lv_obj_set_style_border_color(btn, lv_color_hex(UI_BORDER_STRONG), 0);
		lv_obj_set_style_text_color(btn, lv_color_hex(UI_TEXT), 0);
		lv_obj_set_style_bg_color(btn, lv_color_hex(UI_BTN_PRESS_BG),
					  LV_STATE_PRESSED);
		lv_obj_set_style_border_color(btn, lv_color_hex(UI_GREEN),
					      LV_STATE_PRESSED);
	}

	label = lv_label_create(btn);
	lv_label_set_text(label, text);
	lv_obj_set_style_text_font(label, UI_FONT_BODY, 0);
	lv_obj_center(label);

	if (cb != NULL) {
		lv_obj_add_event_cb(btn, cb, LV_EVENT_CLICKED, NULL);
	}
	if (label_out != NULL) {
		*label_out = label;
	}
	return btn;
}

/* ---------------------------------------------------------------------- */
/* Unread dot                                                             */
/* ---------------------------------------------------------------------- */

static void dot_opa_anim_cb(void *var, int32_t value)
{
	lv_obj_set_style_bg_opa((lv_obj_t *)var, (lv_opa_t)value, 0);
}

static void dot_pulse_done_cb(lv_anim_t *anim)
{
	ARG_UNUSED(anim);

	lv_obj_set_style_bg_opa(unread_dot, LV_OPA_COVER, 0);
	dot_state = DOT_SOLID;
}

static void dot_start_pulse(void)
{
	lv_anim_t anim;

	if (unread_dot == NULL || dot_state != DOT_IDLE) {
		return;
	}

	lv_anim_init(&anim);
	lv_anim_set_var(&anim, unread_dot);
	lv_anim_set_exec_cb(&anim, dot_opa_anim_cb);
	lv_anim_set_values(&anim, LV_OPA_COVER, LV_OPA_TRANSP);
	lv_anim_set_duration(&anim, UI_DOT_PULSE_HALF_MS);
	lv_anim_set_playback_duration(&anim, UI_DOT_PULSE_HALF_MS);
	lv_anim_set_repeat_count(&anim, UI_DOT_PULSE_REPEATS);
	lv_anim_set_path_cb(&anim, lv_anim_path_ease_in_out);
	lv_anim_set_completed_cb(&anim, dot_pulse_done_cb);
	lv_anim_start(&anim);

	dot_state = DOT_PULSE;
}

static void dot_clear(void)
{
	if (unread_dot == NULL) {
		return;
	}

	lv_anim_del(unread_dot, NULL);
	lv_obj_set_style_bg_opa(unread_dot, LV_OPA_TRANSP, 0);
	dot_state = DOT_IDLE;
}

/* ---------------------------------------------------------------------- */
/* Link indicators                                                        */
/* ---------------------------------------------------------------------- */

static void tri_refresh(void)
{
	bool ble_up = link_state[LINKR_UI_LINK_BLE];
	bool any_up = ble_up;

#if IS_ENABLED(CONFIG_LINKR_BLE_BRIDGE_WIFI)
	any_up = any_up || link_state[LINKR_UI_LINK_WIFI] ||
		 link_state[LINKR_UI_LINK_LAN];

	if (tri_label != NULL) {
		char buf[24];
		static const char *const names[LINKR_UI_LINK_COUNT] = {
			"BLE", "WIFI", "LAN"
		};
		size_t used = 0U;

		for (uint8_t i = 0U; i < LINKR_UI_LINK_COUNT; i++) {
			int n = snprintf(buf + used, sizeof(buf) - used,
					 "%s%s%c", used ? " " : "", names[i],
					 link_state[i] ? '+' : '-');

			if (n <= 0 || (size_t)n >= sizeof(buf) - used) {
				break;
			}
			used += (size_t)n;
		}
		label_update_if_changed(tri_label, buf);
		lv_obj_set_style_text_color(
			tri_label, lv_color_hex(any_up ? UI_TEXT : UI_TEXT_MUTED), 0);
	}
#else
	if (tri_label != NULL) {
		lv_obj_set_style_text_color(
			tri_label, lv_color_hex(ble_up ? UI_TEXT : UI_TEXT_MUTED), 0);
	}
#endif

	if (status_led != NULL) {
		lv_obj_set_style_bg_color(
			status_led,
			lv_color_hex(ble_up ? UI_GREEN : UI_DANGER_RED), 0);
	}
	if (term_led != NULL) {
		lv_obj_set_style_bg_color(
			term_led,
			lv_color_hex(ble_up ? UI_GREEN : UI_DANGER_RED), 0);
	}
	if (status_pill != NULL) {
		lv_obj_set_style_border_color(
			status_pill,
			lv_color_hex(any_up ? UI_GREEN : UI_BORDER_STRONG), 0);
	}
}

/* ---------------------------------------------------------------------- */
/* Button & gesture handlers                                              */
/* ---------------------------------------------------------------------- */

static void page_gesture_cb(lv_event_t *event)
{
	lv_indev_t *indev = lv_indev_active();
	lv_dir_t dir;
	uint8_t page;

	ARG_UNUSED(event);

	if (indev == NULL) {
		return;
	}

	dir = lv_indev_get_gesture_dir(indev);
	page = (uint8_t)atomic_get(&active_page);

	if (dir == LV_DIR_LEFT && page == LINKR_UI_PAGE_STATUS) {
		linkr_ui_show_page(LINKR_UI_PAGE_TERMINAL);
	} else if (dir == LV_DIR_RIGHT && page == LINKR_UI_PAGE_TERMINAL) {
		linkr_ui_show_page(LINKR_UI_PAGE_STATUS);
	}
}

static void pair_button_cb(lv_event_t *event)
{
	ARG_UNUSED(event);

	if (linkr_ble_pairing_authorize(CONFIG_LINKR_BLE_PAIRING_WINDOW_MS) == 0) {
		linkr_ui_set_pairing_countdown(CONFIG_LINKR_BLE_PAIRING_WINDOW_MS);
	}
}

static void baud_button_cb(lv_event_t *event)
{
	static const uint32_t cycle[] = { 115200U, 921600U, 460800U };
	uint32_t current = linkr_bridge_uart_baud();
	uint32_t next = cycle[0];
	int err;
	char text[32];

	ARG_UNUSED(event);

	for (size_t i = 0U; i < ARRAY_SIZE(cycle); i++) {
		if (current == cycle[i]) {
			next = cycle[(i + 1U) % ARRAY_SIZE(cycle)];
			break;
		}
	}

	err = linkr_bridge_uart_set_baud(next);
	if (err != 0) {
		snprintk(text, sizeof(text), "baud failed %d", err);
	} else {
		snprintk(text, sizeof(text), "baud -> %u", (unsigned int)next);
	}
	linkr_panel_feedback(text);
}

static void grid_button_cb(lv_event_t *event)
{
	ARG_UNUSED(event);

	linkr_panel_request_grid(!linkr_terminal_wide());
}

/* ---------------------------------------------------------------------- */
/* Page construction                                                      */
/* ---------------------------------------------------------------------- */

static void ui_build_status_page(void)
{
	lv_obj_t *header;

	/* Header bar with brand dot, wordmark, signature status pill and
	 * unread indicator. */
	header = lv_obj_create(page_status_obj);
	lv_obj_remove_style_all(header);
	lv_obj_set_pos(header, 0, 0);
	lv_obj_set_size(header, 240, UI_HEADER_H);
	lv_obj_set_style_bg_color(header, lv_color_hex(UI_PANEL_BG), 0);
	lv_obj_set_style_bg_opa(header, LV_OPA_COVER, 0);
	lv_obj_set_style_border_width(header, 1, 0);
	lv_obj_set_style_border_side(header, LV_BORDER_SIDE_BOTTOM, 0);
	lv_obj_set_style_border_color(header, lv_color_hex(UI_BORDER), 0);
	lv_obj_clear_flag(header, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);

	(void)ui_add_dot(page_status_obj, 8, 11, 6, UI_GREEN);
	(void)ui_add_label(page_status_obj, "Linkr Bee", UI_TEXT, UI_FONT_BODY,
			   19, 5);

#if IS_ENABLED(CONFIG_LINKR_BLE_BRIDGE_WIFI)
	status_pill = ui_add_card(page_status_obj, 106, 4, 110, 20,
				  LV_RADIUS_CIRCLE, UI_RAISED_BG,
				  UI_BORDER_STRONG, 1);
	tri_label = ui_add_label(status_pill, "BLE- WIFI- LAN-",
				 UI_TEXT_MUTED, UI_FONT_SMALL, 0, 0);
	lv_obj_center(tri_label);
#else
	status_pill = ui_add_card(page_status_obj, 162, 4, 54, 20,
				  LV_RADIUS_CIRCLE, UI_RAISED_BG,
				  UI_BORDER_STRONG, 1);
	status_led = ui_add_dot(page_status_obj, 170, 10, 7, UI_DANGER_RED);
	tri_label = ui_add_label(page_status_obj, "BLE",
				 UI_TEXT_MUTED, UI_FONT_SMALL, 181, 6);
#endif

	unread_dot = ui_add_dot(page_status_obj, 222, 9, UI_DOT_SIZE, UI_RX_BLUE);
	lv_obj_set_style_bg_opa(unread_dot, LV_OPA_TRANSP, 0);

#if IS_ENABLED(CONFIG_LINKR_BLE_BRIDGE_WIFI)
	/* Three compact cards (3 rows each). */
	(void)ui_add_card(page_status_obj, UI_CARD_X, UI_CARD1_Y_3, UI_CARD_W,
			  UI_CARD_H_3, UI_CARD_RADIUS, UI_PANEL_BG,
			  UI_BORDER, 1);
	ui_add_card_header(page_status_obj, UI_CARD1_Y_3, "NETWORK", "TERM >");
	field_labels[LINKR_UI_FIELD_IP] =
		ui_add_kv_row(page_status_obj, UI_CARD1_Y_3, 23, 0, "IP");
	field_labels[LINKR_UI_FIELD_WIFI] =
		ui_add_kv_row(page_status_obj, UI_CARD1_Y_3, 23, 1, "WIFI");
	field_labels[LINKR_UI_FIELD_BLE] =
		ui_add_kv_row(page_status_obj, UI_CARD1_Y_3, 23, 2, "BLE");

	(void)ui_add_card(page_status_obj, UI_CARD_X, UI_CARD2_Y_3, UI_CARD_W,
			  UI_CARD_H_3, UI_CARD_RADIUS, UI_PANEL_BG,
			  UI_BORDER, 1);
	ui_add_card_header(page_status_obj, UI_CARD2_Y_3, "UART / TRAFFIC", NULL);
	field_labels[LINKR_UI_FIELD_UART] =
		ui_add_kv_row(page_status_obj, UI_CARD2_Y_3, 23, 0, "UART");
	field_labels[LINKR_UI_FIELD_TRAFFIC] =
		ui_add_kv_row(page_status_obj, UI_CARD2_Y_3, 23, 1, "FLOW");
	field_labels[LINKR_UI_FIELD_BUFFER] =
		ui_add_kv_row(page_status_obj, UI_CARD2_Y_3, 23, 2, "BUF");

	(void)ui_add_card(page_status_obj, UI_CARD_X, UI_CARD3_Y_3, UI_CARD_W,
			  UI_CARD_H_3, UI_CARD_RADIUS, UI_PANEL_BG,
			  UI_BORDER, 1);
	ui_add_card_header(page_status_obj, UI_CARD3_Y_3, "SYSTEM", NULL);
	field_labels[LINKR_UI_FIELD_LAN] =
		ui_add_kv_row(page_status_obj, UI_CARD3_Y_3, 23, 0, "LAN");
	field_labels[LINKR_UI_FIELD_SYSTEM] =
		ui_add_kv_row(page_status_obj, UI_CARD3_Y_3, 23, 1, "UP");
	field_labels[LINKR_UI_FIELD_DAV] =
		ui_add_kv_row(page_status_obj, UI_CARD3_Y_3, 23, 2, "DAV");
#else
	/* Two spacious cards (5 rows each). */
	(void)ui_add_card(page_status_obj, UI_CARD_X, UI_CARD1_Y_2, UI_CARD_W,
			  UI_CARD_H_2, UI_CARD_RADIUS, UI_PANEL_BG,
			  UI_BORDER, 1);
	ui_add_card_header(page_status_obj, UI_CARD1_Y_2, "BLE / UART", "TERM >");
	field_labels[LINKR_UI_FIELD_BLE] =
		ui_add_kv_row(page_status_obj, UI_CARD1_Y_2, 25, 0, "BLE");
	field_labels[LINKR_UI_FIELD_UART] =
		ui_add_kv_row(page_status_obj, UI_CARD1_Y_2, 25, 1, "UART");
	field_labels[LINKR_UI_FIELD_TRAFFIC] =
		ui_add_kv_row(page_status_obj, UI_CARD1_Y_2, 25, 2, "FLOW");
	field_labels[LINKR_UI_FIELD_BUFFER] =
		ui_add_kv_row(page_status_obj, UI_CARD1_Y_2, 25, 3, "BUF");
	field_labels[LINKR_UI_FIELD_BLE_DROP] =
		ui_add_kv_row(page_status_obj, UI_CARD1_Y_2, 25, 4, "DROP");

	(void)ui_add_card(page_status_obj, UI_CARD_X, UI_CARD2_Y_2, UI_CARD_W,
			  UI_CARD_H_2, UI_CARD_RADIUS, UI_PANEL_BG,
			  UI_BORDER, 1);
	ui_add_card_header(page_status_obj, UI_CARD2_Y_2, "SYSTEM", NULL);
	field_labels[LINKR_UI_FIELD_SYSTEM] =
		ui_add_kv_row(page_status_obj, UI_CARD2_Y_2, 25, 0, "UP");
	field_labels[LINKR_UI_FIELD_RESET] =
		ui_add_kv_row(page_status_obj, UI_CARD2_Y_2, 25, 1, "RST");
	field_labels[LINKR_UI_FIELD_FW] =
		ui_add_kv_row(page_status_obj, UI_CARD2_Y_2, 25, 2, "FW");
	field_labels[LINKR_UI_FIELD_GRID] =
		ui_add_kv_row(page_status_obj, UI_CARD2_Y_2, 25, 3, "GRID");
	field_labels[LINKR_UI_FIELD_PSRAM] =
		ui_add_kv_row(page_status_obj, UI_CARD2_Y_2, 25, 4, "PSRAM");
#endif

	/* Inset severity-coded feedback bar. */
	feedback_bar = ui_add_card(page_status_obj, UI_FEEDBACK_X, UI_FEEDBACK_Y,
				   UI_FEEDBACK_W, UI_FEEDBACK_H, 6,
				   UI_INSET_BG, UI_BORDER, 1);
	feedback_dot = ui_add_dot(page_status_obj, 14, UI_FEEDBACK_Y + 7, 6,
				  UI_TEXT_DIM);
	feedback_label = ui_add_label(page_status_obj, "rx idle | no drops",
				      UI_TEXT_MUTED, UI_FONT_SMALL, 25,
				      UI_FEEDBACK_Y + 2);
	lv_obj_set_width(feedback_label, 202);
	lv_label_set_long_mode(feedback_label, LV_LABEL_LONG_CLIP);
	feedback_tone = LINKR_UI_TONE_MUTED;

	/* Bottom action row: PAIR is the single primary green action. */
	pair_btn = ui_add_button(page_status_obj, "PAIR", UI_CARD_X, UI_BTN_Y,
				 UI_BTN_W, UI_BTN_H, true, pair_button_cb,
				 &pair_label);
	(void)ui_add_button(page_status_obj, "BAUD",
			    UI_CARD_X + UI_BTN_W + UI_BTN_GAP, UI_BTN_Y,
			    UI_BTN_W, UI_BTN_H, false, baud_button_cb, NULL);
	(void)ui_add_button(page_status_obj, "38x24",
			    UI_CARD_X + 2 * (UI_BTN_W + UI_BTN_GAP), UI_BTN_Y,
			    UI_BTN_W, UI_BTN_H, false, grid_button_cb,
			    &grid_label);

	tri_refresh();
}

static void ui_build_terminal_page(void)
{
	lv_obj_t *bar_bg;

	bar_bg = lv_obj_create(page_term_obj);
	lv_obj_remove_style_all(bar_bg);
	lv_obj_set_pos(bar_bg, 0, 0);
	lv_obj_set_size(bar_bg, 240, UI_TERM_BAR_H);
	lv_obj_set_style_bg_color(bar_bg, lv_color_hex(UI_PANEL_BG), 0);
	lv_obj_set_style_bg_opa(bar_bg, LV_OPA_COVER, 0);
	lv_obj_set_style_border_width(bar_bg, 1, 0);
	lv_obj_set_style_border_side(bar_bg, LV_BORDER_SIDE_BOTTOM, 0);
	lv_obj_set_style_border_color(bar_bg, lv_color_hex(UI_BORDER), 0);
	lv_obj_clear_flag(bar_bg, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);

	term_led = ui_add_dot(page_term_obj, 6, 8, 6, UI_DANGER_RED);

	term_bar_left = ui_add_label(page_term_obj, "38x24  115200", UI_TEXT,
				     UI_FONT_SMALL, 16, 3);
	lv_obj_set_width(term_bar_left, 132);
	lv_label_set_long_mode(term_bar_left, LV_LABEL_LONG_CLIP);

	term_bar_right = ui_add_label(page_term_obj, "0/s", UI_TEXT_MUTED,
				      UI_FONT_SMALL, 150, 3);
	lv_obj_set_width(term_bar_right, 84);
	lv_obj_set_style_text_align(term_bar_right, LV_TEXT_ALIGN_RIGHT, 0);
	lv_label_set_long_mode(term_bar_right, LV_LABEL_LONG_CLIP);
	term_right_tone = LINKR_UI_TONE_MUTED;

	term_card = ui_add_card(page_term_obj, UI_TERM_CARD_X, UI_TERM_CARD_Y,
				UI_TERM_CARD_W, UI_TERM_CARD_H, 8,
				UI_TERM_BG, UI_BORDER, 1);

	term_cont = lv_obj_create(page_term_obj);
	lv_obj_set_size(term_cont, UI_TERM_WIDTH,
			LINKR_TERM_ROWS_NARROW * UI_TERM_PITCH);
	lv_obj_set_pos(term_cont, UI_TERM_X, UI_TERM_Y);
	lv_obj_set_style_bg_opa(term_cont, LV_OPA_TRANSP, 0);
	lv_obj_set_style_border_width(term_cont, 0, 0);
	lv_obj_set_style_radius(term_cont, 0, 0);
	lv_obj_set_style_pad_all(term_cont, 0, 0);
	lv_obj_clear_flag(term_cont, LV_OBJ_FLAG_SCROLLABLE);
	lv_obj_add_flag(term_cont, LV_OBJ_FLAG_EVENT_BUBBLE);

	term_font = UI_TERM_FONT;
	term_rows = LINKR_TERM_ROWS_NARROW;
	term_cols = LINKR_TERM_COLS_NARROW;
	term_pitch = UI_TERM_PITCH;
	term_line_h = 11;
	term_adv = 88;

	term_canvas = lv_canvas_create(term_cont);
	lv_obj_set_pos(term_canvas, 0, 0);
	lv_canvas_set_buffer(term_canvas, term_canvas_buf, UI_TERM_WIDTH,
			     LINKR_TERM_ROWS_NARROW * UI_TERM_PITCH,
			     LV_COLOR_FORMAT_RGB565);
	term_canvas_w = UI_TERM_WIDTH;
	term_canvas_h = LINKR_TERM_ROWS_NARROW * UI_TERM_PITCH;
	term_bpp = 2;
	fill565(term_canvas_buf, term_canvas_w, term_canvas_h, 0, 0,
		term_canvas_w, term_canvas_h, rgb565(UI_TERM_BG));
	lv_obj_clear_flag(term_canvas,
			  LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
	lv_obj_add_flag(term_canvas, LV_OBJ_FLAG_EVENT_BUBBLE);
}

static void ui_build(void)
{
	lv_obj_t *scr = lv_screen_active();

	lv_obj_set_style_bg_color(scr, lv_color_hex(UI_BG_COLOR), 0);
	lv_obj_set_style_bg_opa(scr, LV_OPA_COVER, 0);

	page_status_obj = ui_add_page(scr);
	page_term_obj = ui_add_page(scr);
	lv_obj_add_flag(page_term_obj, LV_OBJ_FLAG_HIDDEN);

	lv_obj_add_flag(page_status_obj, LV_OBJ_FLAG_EVENT_BUBBLE);
	lv_obj_add_flag(page_term_obj, LV_OBJ_FLAG_EVENT_BUBBLE);
	lv_obj_add_event_cb(scr, page_gesture_cb, LV_EVENT_GESTURE, NULL);

	ui_build_status_page();
	ui_build_terminal_page();

	lv_obj_update_layout(scr);
}

static void touch_read_cb(lv_indev_t *indev, lv_indev_data_t *data)
{
	uint16_t x = 0U;
	uint16_t y = 0U;

	ARG_UNUSED(indev);

	if (linkr_touch_read(&x, &y)) {
		data->point.x = (lv_coord_t)x;
		data->point.y = (lv_coord_t)y;
		data->state = LV_INDEV_STATE_PRESSED;
	} else {
		data->state = LV_INDEV_STATE_RELEASED;
	}
}

static void ui_input_init(void)
{
	lv_indev_t *indev;

	if (linkr_touch_init() != 0) {
		LOG_WRN("touch input disabled");
		return;
	}

	indev = lv_indev_create();
	lv_indev_set_type(indev, LV_INDEV_TYPE_POINTER);
	lv_indev_set_read_cb(indev, touch_read_cb);
	lv_indev_set_display(indev, lv_display_get_default());
}

/* ---------------------------------------------------------------------- */
/* Public API                                                             */
/* ---------------------------------------------------------------------- */

void linkr_ui_set_field_toned(enum linkr_ui_field field, const char *text,
			      enum linkr_ui_tone tone)
{
	if ((unsigned int)field >= LINKR_UI_FIELD_COUNT || text == NULL) {
		return;
	}

#if defined(CONFIG_LV_Z_LVGL_MUTEX)
	lvgl_lock();
#endif
	if (field_labels[field] != NULL) {
		label_update_if_changed(field_labels[field], text);
		if (field_tones[field] != tone) {
			field_tones[field] = tone;
			lv_obj_set_style_text_color(
				field_labels[field],
				lv_color_hex(tone_color(tone)), 0);
		}
	}
#if defined(CONFIG_LV_Z_LVGL_MUTEX)
	lvgl_unlock();
#endif
}

void linkr_ui_set_field(enum linkr_ui_field field, const char *text)
{
	linkr_ui_set_field_toned(field, text, LINKR_UI_TONE_NORMAL);
}

void linkr_ui_set_feedback_toned(const char *text, enum linkr_ui_tone tone)
{
	if (text == NULL) {
		return;
	}

#if defined(CONFIG_LV_Z_LVGL_MUTEX)
	lvgl_lock();
#endif
	if (feedback_label != NULL) {
		label_update_if_changed(feedback_label, text);
		if (feedback_tone != tone) {
			uint32_t border = (tone == LINKR_UI_TONE_MUTED ||
					   tone == LINKR_UI_TONE_NORMAL) ?
					  UI_BORDER : tone_dot_color(tone);

			feedback_tone = tone;
			lv_obj_set_style_text_color(
				feedback_label,
				lv_color_hex(tone_color(tone)), 0);
			if (feedback_dot != NULL) {
				lv_obj_set_style_bg_color(
					feedback_dot,
					lv_color_hex(tone_dot_color(tone)), 0);
			}
			if (feedback_bar != NULL) {
				lv_obj_set_style_border_color(
					feedback_bar,
					lv_color_hex(border), 0);
			}
		}
	}
#if defined(CONFIG_LV_Z_LVGL_MUTEX)
	lvgl_unlock();
#endif
}

void linkr_ui_set_feedback(const char *text)
{
	linkr_ui_set_feedback_toned(text, LINKR_UI_TONE_OK);
}

void linkr_ui_set_pairing_countdown(int32_t remaining_ms)
{
	int32_t secs = (remaining_ms > 0) ? (remaining_ms + 999) / 1000 : 0;

#if defined(CONFIG_LV_Z_LVGL_MUTEX)
	lvgl_lock();
#endif
	if (pair_btn != NULL && pair_label != NULL && secs != pair_countdown_s) {
		bool was_active = (pair_countdown_s > 0);
		bool is_active = (secs > 0);

		pair_countdown_s = secs;
		if (is_active) {
			char buf[12];

			snprintf(buf, sizeof(buf), "%ds", (int)secs);
			label_update_if_changed(pair_label, buf);
			if (!was_active) {
				lv_obj_set_style_bg_color(
					pair_btn, lv_color_hex(UI_WARN_AMBER), 0);
				lv_obj_set_style_border_color(
					pair_btn, lv_color_hex(UI_WARN_AMBER), 0);
			}
		} else {
			label_update_if_changed(pair_label, "PAIR");
			if (was_active) {
				lv_obj_set_style_bg_color(
					pair_btn, lv_color_hex(UI_GREEN), 0);
				lv_obj_set_style_border_color(
					pair_btn, lv_color_hex(UI_GREEN), 0);
			}
		}
	}
#if defined(CONFIG_LV_Z_LVGL_MUTEX)
	lvgl_unlock();
#endif
}

void linkr_ui_set_link(enum linkr_ui_link link, bool ok)
{
	if ((unsigned int)link >= LINKR_UI_LINK_COUNT) {
		return;
	}

#if defined(CONFIG_LV_Z_LVGL_MUTEX)
	lvgl_lock();
#endif
	if (link_state[link] != ok) {
		link_state[link] = ok;
		tri_refresh();
	}
#if defined(CONFIG_LV_Z_LVGL_MUTEX)
	lvgl_unlock();
#endif
}

void linkr_ui_show_page(uint8_t page)
{
	bool changed = false;

	if (page_status_obj == NULL || page >= LINKR_UI_PAGE_COUNT) {
		return;
	}
#if defined(CONFIG_LV_Z_LVGL_MUTEX)
	lvgl_lock();
#endif
	if (page != (uint8_t)atomic_get(&active_page)) {
		if (page == LINKR_UI_PAGE_TERMINAL) {
			lv_obj_add_flag(page_status_obj, LV_OBJ_FLAG_HIDDEN);
			lv_obj_clear_flag(page_term_obj, LV_OBJ_FLAG_HIDDEN);
			linkr_terminal_unread_clear();
			dot_clear();
		} else {
			lv_obj_add_flag(page_term_obj, LV_OBJ_FLAG_HIDDEN);
			lv_obj_clear_flag(page_status_obj, LV_OBJ_FLAG_HIDDEN);
		}
		atomic_set(&active_page, (atomic_val_t)page);
		changed = true;
	}
#if defined(CONFIG_LV_Z_LVGL_MUTEX)
	lvgl_unlock();
#endif
	if (changed && page == LINKR_UI_PAGE_TERMINAL) {
		linkr_terminal_request_redraw();
	}
}

uint8_t linkr_ui_active_page(void)
{
	return (uint8_t)atomic_get(&active_page);
}

void linkr_ui_set_terminal_metrics(const char *left, const char *right,
				   enum linkr_ui_tone right_tone)
{
#if defined(CONFIG_LV_Z_LVGL_MUTEX)
	lvgl_lock();
#endif
	if (left != NULL && term_bar_left != NULL) {
		label_update_if_changed(term_bar_left, left);
	}
	if (right != NULL && term_bar_right != NULL) {
		label_update_if_changed(term_bar_right, right);
		if (term_right_tone != right_tone) {
			term_right_tone = right_tone;
			lv_obj_set_style_text_color(
				term_bar_right,
				lv_color_hex(tone_color(right_tone)), 0);
		}
	}
#if defined(CONFIG_LV_Z_LVGL_MUTEX)
	lvgl_unlock();
#endif
}

void linkr_ui_set_terminal_bar(const char *text)
{
	linkr_ui_set_terminal_metrics(text, "", LINKR_UI_TONE_MUTED);
}

void linkr_ui_terminal_unread(bool unread)
{
	if (unread_dot == NULL) {
		return;
	}

#if defined(CONFIG_LV_Z_LVGL_MUTEX)
	lvgl_lock();
#endif
	if (unread && (uint8_t)atomic_get(&active_page) != LINKR_UI_PAGE_TERMINAL) {
		dot_start_pulse();
	}
#if defined(CONFIG_LV_Z_LVGL_MUTEX)
	lvgl_unlock();
#endif
}

static uint16_t mix565(uint16_t fg, uint16_t bg, uint8_t alpha)
{
	uint32_t fr = (fg >> 11) & 0x1FU;
	uint32_t fgc = (fg >> 5) & 0x3FU;
	uint32_t fb = fg & 0x1FU;
	uint32_t br = (bg >> 11) & 0x1FU;
	uint32_t bgc = (bg >> 5) & 0x3FU;
	uint32_t bb = bg & 0x1FU;
	uint32_t r = (fr * alpha + br * (255U - alpha)) / 255U;
	uint32_t g = (fgc * alpha + bgc * (255U - alpha)) / 255U;
	uint32_t b = (fb * alpha + bb * (255U - alpha)) / 255U;

	return (uint16_t)((r << 11) | (g << 5) | b);
}

static void blit_glyph(uint16_t *fb, uint16_t fb_w, uint16_t fb_h,
		       int32_t x, int32_t y, const lv_font_glyph_dsc_t *g,
		       const uint8_t *bmp, uint8_t bpp, uint16_t fg, uint16_t bg)
{
	for (uint16_t gy = 0U; gy < g->box_h; gy++) {
		int32_t py = y + (int32_t)gy;

		if (py < 0 || py >= (int32_t)fb_h) {
			continue;
		}
		for (uint16_t gx = 0U; gx < g->box_w; gx++) {
			int32_t px = x + (int32_t)gx;
			uint32_t bit;
			uint8_t alpha;

			if (px < 0 || px >= (int32_t)fb_w) {
				continue;
			}
			bit = (uint32_t)gy * g->box_w + gx;
			if (bpp == 1U) {
				alpha = ((bmp[bit >> 3] >> (7U - (bit & 7U))) & 1U) ?
					255U : 0U;
			} else {
				uint32_t bit2 = bit * 2U;
				uint8_t value = (bmp[bit2 >> 3] >> (6U - (bit2 & 7U))) & 3U;

				alpha = (uint8_t)(value * 85U);
			}
			if (alpha == 0U) {
				continue;
			}
			fb[(size_t)py * fb_w + px] = (alpha == 255U) ?
				fg : mix565(fg, bg, alpha);
		}
	}
}

void linkr_ui_terminal_render(uint8_t rows, uint8_t cols, const char *cells,
			      size_t stride, const uint8_t *fg, const uint8_t *bg)
{
	uint16_t *fb = term_canvas_buf;
	uint16_t bg_fill = rgb565(UI_TERM_BG);
	uint16_t fb_w;
	uint16_t fb_h;
	const lv_font_t *font;
	uint8_t bpp;

	if (fg == NULL || bg == NULL) {
		return;
	}

#if defined(CONFIG_LV_Z_LVGL_MUTEX)
	lvgl_lock();
#endif
	if (term_canvas == NULL) {
#if defined(CONFIG_LV_Z_LVGL_MUTEX)
		lvgl_unlock();
#endif
		return;
	}
	fb_w = term_canvas_w;
	fb_h = term_canvas_h;
	font = term_font;
	bpp = term_bpp;
	if (rows > term_rows) {
		rows = term_rows;
	}
	if (cols > term_cols) {
		cols = term_cols;
	}

	fill565(fb, fb_w, fb_h, 0, 0, fb_w, fb_h, bg_fill);

	for (uint8_t row = 0U; row < rows; row++) {
		int32_t y = (int32_t)row * term_pitch;
		uint8_t col = 0U;

		while (col < cols) {
			size_t index = (size_t)row * LINKR_TERM_COLS_MAX + col;
			uint8_t f = fg[index];
			uint8_t b = bg[index];
			uint8_t end = (uint8_t)(col + 1U);
			uint16_t run_bg;

			while (end < cols) {
				size_t next = (size_t)row * LINKR_TERM_COLS_MAX + end;

				if (fg[next] != f || bg[next] != b) {
					break;
				}
				end++;
			}

			run_bg = (b != 0xFFU) ?
				 rgb565(term_palette[b & 0x0FU]) : bg_fill;
			if (b != 0xFFU) {
				int32_t x0 = ((int32_t)col * term_adv) >> 4;
				int32_t x1 = ((int32_t)end * term_adv) >> 4;

				fill565(fb, fb_w, fb_h, x0, y, x1 - x0,
					term_line_h, run_bg);
			}

			for (uint8_t c = col; c < end; c++) {
				char ch = cells[(size_t)row * stride + c];
				lv_font_glyph_dsc_t g;

				if (ch < 0x20 || ch > 0x7E) {
					continue;
				}
				if (!lv_font_get_glyph_dsc(font, &g, (uint8_t)ch, 0)) {
					continue;
				}
				g.req_raw_bitmap = 1;
				const uint8_t *bmp =
					(const uint8_t *)font->get_glyph_bitmap(&g, NULL);

				if (bmp == NULL || g.box_w == 0U || g.box_h == 0U) {
					continue;
				}
				int32_t gx = (((int32_t)c * term_adv) >> 4) + g.ofs_x;
				int32_t gy = y + (font->line_height - font->base_line) -
					     g.box_h - g.ofs_y;

				blit_glyph(fb, fb_w, fb_h, gx, gy, &g, bmp, bpp,
					   rgb565(term_palette[f & 0x0FU]), run_bg);
			}
			col = end;
		}
	}

	lv_obj_invalidate(term_canvas);
#if defined(CONFIG_LV_Z_LVGL_MUTEX)
	lvgl_unlock();
#endif
}

void linkr_ui_terminal_set_geometry(bool wide)
{
	lv_coord_t width;
	lv_coord_t height;

#if defined(CONFIG_LV_Z_LVGL_MUTEX)
	lvgl_lock();
#endif
	if (term_cont == NULL || term_canvas == NULL) {
#if defined(CONFIG_LV_Z_LVGL_MUTEX)
		lvgl_unlock();
#endif
		return;
	}

	term_font = wide ? UI_TERM_FONT_WIDE : UI_TERM_FONT;
	term_pitch = wide ? UI_TERM_PITCH_WIDE : UI_TERM_PITCH;
	term_line_h = wide ? 6 : 11;
	term_rows = wide ? LINKR_TERM_ROWS_WIDE : LINKR_TERM_ROWS_NARROW;
	term_cols = wide ? LINKR_TERM_COLS_WIDE : LINKR_TERM_COLS_NARROW;
	term_adv = wide ? 48 : 88;
	term_bpp = wide ? 1 : 2;
	width = wide ? UI_TERM_WIDTH_WIDE : UI_TERM_WIDTH;
	height = (lv_coord_t)term_rows * term_pitch;

	if (term_card != NULL) {
		lv_obj_set_pos(term_card,
			       wide ? UI_TERM_CARD_X_WIDE : UI_TERM_CARD_X,
			       wide ? UI_TERM_CARD_Y_WIDE : UI_TERM_CARD_Y);
		lv_obj_set_size(term_card,
				wide ? UI_TERM_CARD_W_WIDE : UI_TERM_CARD_W,
				wide ? UI_TERM_CARD_H_WIDE : UI_TERM_CARD_H);
		lv_obj_set_style_radius(term_card, wide ? 0 : 8, 0);
		lv_obj_set_style_border_width(term_card, wide ? 0 : 1, 0);
	}
	lv_obj_set_pos(term_cont, wide ? UI_TERM_X_WIDE : UI_TERM_X,
		       wide ? UI_TERM_Y_WIDE : UI_TERM_Y);
	lv_obj_set_size(term_cont, width, height);
	lv_canvas_set_buffer(term_canvas, term_canvas_buf, width, height,
			     LV_COLOR_FORMAT_RGB565);
	term_canvas_w = (uint16_t)width;
	term_canvas_h = (uint16_t)height;
	fill565(term_canvas_buf, term_canvas_w, term_canvas_h, 0, 0,
		term_canvas_w, term_canvas_h, rgb565(UI_TERM_BG));
	lv_obj_update_layout(term_cont);
	if (grid_label != NULL) {
		label_update_if_changed(grid_label, wide ? "80x49" : "38x24");
	}
#if defined(CONFIG_LV_Z_LVGL_MUTEX)
	lvgl_unlock();
#endif
}

static int linkr_ui_init(void)
{
#if defined(CONFIG_LV_Z_LVGL_MUTEX)
	lvgl_lock();
#endif
	ui_build();
	ui_input_init();
#if defined(CONFIG_LV_Z_LVGL_MUTEX)
	lvgl_unlock();
#endif

	LOG_INF("status screen ready (2 pages)");
	return 0;
}

/* After LVGL auto-init (90), after panel clear (89). */
SYS_INIT(linkr_ui_init, APPLICATION, 91);

#else /* !(CONFIG_LINKR_LCD && CONFIG_LVGL) */

void linkr_ui_set_field(enum linkr_ui_field field, const char *text)
{
	ARG_UNUSED(field);
	ARG_UNUSED(text);
}

void linkr_ui_set_field_toned(enum linkr_ui_field field, const char *text,
			      enum linkr_ui_tone tone)
{
	ARG_UNUSED(field);
	ARG_UNUSED(text);
	ARG_UNUSED(tone);
}

void linkr_ui_set_feedback(const char *text)
{
	ARG_UNUSED(text);
}

void linkr_ui_set_feedback_toned(const char *text, enum linkr_ui_tone tone)
{
	ARG_UNUSED(text);
	ARG_UNUSED(tone);
}

void linkr_ui_set_pairing_countdown(int32_t remaining_ms)
{
	ARG_UNUSED(remaining_ms);
}

void linkr_ui_set_link(enum linkr_ui_link link, bool ok)
{
	ARG_UNUSED(link);
	ARG_UNUSED(ok);
}

void linkr_ui_show_page(uint8_t page)
{
	ARG_UNUSED(page);
}

uint8_t linkr_ui_active_page(void)
{
	return LINKR_UI_PAGE_STATUS;
}

void linkr_ui_set_terminal_bar(const char *text)
{
	ARG_UNUSED(text);
}

void linkr_ui_set_terminal_metrics(const char *left, const char *right,
				   enum linkr_ui_tone right_tone)
{
	ARG_UNUSED(left);
	ARG_UNUSED(right);
	ARG_UNUSED(right_tone);
}

void linkr_ui_terminal_unread(bool unread)
{
	ARG_UNUSED(unread);
}

void linkr_ui_terminal_render(uint8_t rows, uint8_t cols, const char *cells,
			      size_t stride, const uint8_t *fg, const uint8_t *bg)
{
	ARG_UNUSED(rows);
	ARG_UNUSED(cols);
	ARG_UNUSED(cells);
	ARG_UNUSED(stride);
	ARG_UNUSED(fg);
	ARG_UNUSED(bg);
}

void linkr_ui_terminal_set_geometry(bool wide)
{
	ARG_UNUSED(wide);
}

#endif /* CONFIG_LINKR_LCD && CONFIG_LVGL */
