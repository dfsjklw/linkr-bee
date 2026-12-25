/*
 * Status page aggregator for the Waveshare panel.
 *
 * One delayed work samples every device-side value once a second, formats it
 * into a fixed set of single-line fields and pushes the result to linkr_ui.
 * Keeping the formatting here (and not in linkr_ui.c) means the layout never
 * has to know where a number came from, and adding a field is a one-place
 * change.
 *
 * Runs on the system workqueue: no thread and no stack of its own, because
 * internal SRAM only has a few kilobytes left next to the BLE/WiFi stacks.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/atomic.h>
#include <zephyr/sys/mem_stats.h>
#include <zephyr/version.h>
#include <zephyr/sys/sys_heap.h>

#include <stdio.h>
#include <string.h>

#include "linkr_panel.h"
#include "linkr_ui.h"

#if defined(CONFIG_LINKR_LCD) && defined(CONFIG_LVGL)

#if IS_ENABLED(CONFIG_CPU_LOAD)
#include <zephyr/sys/cpu_load.h>
#endif
#if defined(CONFIG_ESP_SPIRAM)
#include <esp_psram.h>
#endif

#include "ble_security.h"
#include "ble_peers.h"
#include "watchdog.h"
#include "linkr_bridge_stats.h"
#include "linkr_terminal.h"
#include "uart_autobaud.h"
#include "wifi.h"
#include "ws_bridge.h"

LOG_MODULE_REGISTER(linkr_panel, CONFIG_LOG_DEFAULT_LEVEL);

#define PANEL_PERIOD_MS   1000
#define FEEDBACK_HOLD_MS  3000

static struct k_work_delayable panel_work;
/* Grid changes are applied from the workqueue, never in the caller's context:
 * the @g= management command runs on the BLE/LAN thread and the grid switch
 * rebuilds LVGL objects (font, canvas, row labels). */
static struct k_work grid_work;
static atomic_t grid_request_wide;

/* 64-bit running totals, fed by draining the 32-bit ISR deltas once a second.
 * At 921600 baud the raw counters wrap in ~13 hours, so the drain interval is
 * what keeps the displayed value honest.
 */
static uint64_t rx_total;
static uint64_t tx_total;

/* Bytes in the last one-second window. */
static uint32_t rx_rate;
static uint32_t tx_rate;

static K_MUTEX_DEFINE(feedback_lock);
static char feedback_msg[32];
static int64_t feedback_until;

/* ---------------------------------------------------------------------- */
/* Formatting helpers                                                     */
/* ---------------------------------------------------------------------- */

/* 1234 -> "1.2K". One decimal is enough to tell 1.2K from 12K from 120K. */
static void format_quantity(char *buf, size_t len, uint64_t value)
{
	static const struct {
		uint64_t scale;
		char suffix;
	} units[] = {
		{ 1000000000ULL, 'G' },
		{ 1000000ULL, 'M' },
		{ 1000ULL, 'K' },
	};

	for (size_t i = 0U; i < ARRAY_SIZE(units); i++) {
		if (value >= units[i].scale) {
			snprintf(buf, len, "%u.%u%c", (unsigned int)(value / units[i].scale),
				 (unsigned int)((value % units[i].scale) / (units[i].scale / 10U)),
				 units[i].suffix);
			return;
		}
	}

	snprintf(buf, len, "%u", (unsigned int)value);
}

static void format_uptime(char *buf, size_t len)
{
	int64_t seconds = k_uptime_get() / 1000;

	snprintf(buf, len, "%02d:%02d:%02d", (int)(seconds / 3600),
		 (int)((seconds / 60) % 60), (int)(seconds % 60));
}

#if IS_ENABLED(CONFIG_LINKR_BLE_BRIDGE_WIFI)
/* Pull "key=value" out of a comma-separated status line ("wifi=connected,
 * ssid=lab,ip=10.0.0.2"). The value is truncated to @p len.
 */
static void extract_field(const char *line, const char *key, char *out, size_t len)
{
	size_t key_len = strlen(key);
	const char *p = line;

	out[0] = '\0';
	if (line == NULL) {
		return;
	}

	while ((p = strstr(p, key)) != NULL) {
		/* Only match a whole key: "ip=" must not match inside "rip=". */
		if ((p == line || p[-1] == ',' || p[-1] == ' ') && p[key_len] == '=') {
			const char *value = p + key_len + 1U;
			size_t n = strcspn(value, ", ");

			if (n >= len) {
				n = len - 1U;
			}
			memcpy(out, value, n);
			out[n] = '\0';
			return;
		}
		p += key_len;
	}
}

/* ---------------------------------------------------------------------- */
/* Field updates                                                          */
/* ---------------------------------------------------------------------- */

static void update_network(void)
{
	char status[80] = "";
	char ip[24] = "";
	char ssid[33] = "";
	char line[48];

	(void)linkr_wifi_status(status, sizeof(status));
	extract_field(status, "ssid", ssid, sizeof(ssid));
	extract_field(status, "ip", ip, sizeof(ip));

	if (strcmp(ip, "down") == 0 || ip[0] == '\0') {
		snprintf(line, sizeof(line), "wifi %s",
			 linkr_wifi_state_name(linkr_wifi_get_state()));
		linkr_ui_set_field(LINKR_UI_FIELD_IP, line);
	} else {
		linkr_ui_set_field(LINKR_UI_FIELD_IP, ip);
	}

	/* Card 1 row 2: which network and how healthy. The host count moved to
	 * the BLE row, and the channel is back now that there is room.
	 */
	if (ssid[0] != '\0') {
		int rssi = 0;
		unsigned int channel = 0U;

		if (linkr_wifi_link_info(&rssi, &channel) == 0) {
			snprintf(line, sizeof(line), "%.12s %ddBm ch%u", ssid, rssi, channel);
		} else {
			snprintf(line, sizeof(line), "%.12s --dBm", ssid);
		}
	} else {
		snprintf(line, sizeof(line), "no ssid");
	}
	linkr_ui_set_field(LINKR_UI_FIELD_WIFI, line);

	linkr_ui_set_link(LINKR_UI_LINK_WIFI, linkr_wifi_has_ip());
}

static void update_lan(void)
{
	char ws[96] = "";
	char state[12] = "";
	char port[8] = "";
	char clients[8] = "";
	char line[48];

	(void)linkr_ws_diagnostics(ws, sizeof(ws));

	linkr_ui_set_link(LINKR_UI_LINK_LAN, strstr(ws, "state=up") != NULL);

	extract_field(ws, "state", state, sizeof(state));
	extract_field(ws, "port", port, sizeof(port));
	extract_field(ws, "clients", clients, sizeof(clients));

	snprintf(line, sizeof(line), "ws %s:%s  cli %s", state, port, clients);
	linkr_ui_set_field(LINKR_UI_FIELD_LAN, line);
}

/* Card 3 row 3: WebDAV log upload. The failure count earns its place because
 * an upload error is otherwise completely silent -- it only reaches the "@i?"
 * diagnostics, never the panel.
 */
static void update_dav(void)
{
	char diag[96] = "";
	char state[8] = "";
	char queue[8] = "";
	char failures[8] = "";
	char line[48];

	(void)linkr_upload_diagnostics(diag, sizeof(diag));

	extract_field(diag, "state", state, sizeof(state));
	extract_field(diag, "queue", queue, sizeof(queue));
	extract_field(diag, "failures", failures, sizeof(failures));

	snprintf(line, sizeof(line), "dav %s  q %s  fail %s", state, queue, failures);
	linkr_ui_set_field(LINKR_UI_FIELD_DAV, line);
}
#endif /* CONFIG_LINKR_BLE_BRIDGE_WIFI */

/* The BLE link itself. This is the row that answers "can the console work at
 * all" -- `advertising` means nobody is connected, `connected open` means
 * unencrypted, `connected enc L2` is the post-pairing state.
 */
static void update_ble(void)
{
	char state[24] = "";
	const char *short_state;
	char line[48];
	enum linkr_ui_tone tone = LINKR_UI_TONE_MUTED;

	(void)linkr_bridge_ble_format(state, sizeof(state));

	if (strncmp(state, "connected ", 10) == 0) {
		short_state = state + 10;
		tone = (strstr(short_state, "enc") != NULL) ?
		       LINKR_UI_TONE_OK : LINKR_UI_TONE_WARN;
	} else if (strcmp(state, "advertising") == 0) {
		short_state = "adv";
	} else {
		short_state = state;
	}

	snprintf(line, sizeof(line), "%s  h%u/8", short_state,
		 linkr_bridge_bond_count());
	linkr_ui_set_field_toned(LINKR_UI_FIELD_BLE, line, tone);

	linkr_ui_set_link(LINKR_UI_LINK_BLE, linkr_bridge_ble_connected());
}

static void update_uart(void)
{
	char frame[24];
	char line[48];

	(void)linkr_bridge_uart_format(frame, sizeof(frame));
	{
		char *no_flow = strstr(frame, " no-flow");

		if (no_flow != NULL) {
			*no_flow = '\0';
		}
	}

	if (!IS_ENABLED(CONFIG_LINKR_BLE_BRIDGE_UART_AUTOBAUD)) {
		snprintf(line, sizeof(line), "%s", frame);
	} else if (linkr_uart_autobaud_running() || !linkr_uart_autobaud_verified()) {
		snprintf(line, sizeof(line), "%s  probe", frame);
	} else {
		snprintf(line, sizeof(line), "%s  lock", frame);
	}
	linkr_ui_set_field_toned(LINKR_UI_FIELD_UART, line, LINKR_UI_TONE_NORMAL);
}

static void update_counters(void)
{
	char rx_text[12];
	char tx_text[12];
	char rate_text[12];
	char line[48];

	format_quantity(rx_text, sizeof(rx_text), rx_total);
	format_quantity(tx_text, sizeof(tx_text), tx_total);
	format_quantity(rate_text, sizeof(rate_text), rx_rate);

	snprintf(line, sizeof(line), "%s / %s  %s/s", rx_text, tx_text, rate_text);
	linkr_ui_set_field_toned(LINKR_UI_FIELD_TRAFFIC, line,
				 rx_rate > 0U ? LINKR_UI_TONE_RX :
						LINKR_UI_TONE_NORMAL);
}

static void update_health(void)
{
	char line[40];
	uint32_t drops = linkr_bridge_drop_count();

	(void)linkr_bridge_health_format(line, sizeof(line));
	linkr_ui_set_field_toned(LINKR_UI_FIELD_BUFFER, line,
				 drops > 0U ? LINKR_UI_TONE_DANGER :
					      LINKR_UI_TONE_NORMAL);
}

static void update_system(void)
{
	char uptime[24];
	char line[48];
	struct k_heap *heaps = NULL;
	struct sys_memory_stats stats;

	format_uptime(uptime, sizeof(uptime));

	if (IS_ENABLED(CONFIG_SYS_HEAP_RUNTIME_STATS) && k_heap_array_get(&heaps) >= 1 &&
	    sys_heap_runtime_stats_get(&heaps[0].heap, &stats) == 0) {
		snprintf(line, sizeof(line), "%s  heap %uK", uptime,
			 (unsigned int)(stats.free_bytes / 1024U));
	} else {
		snprintf(line, sizeof(line), "%s", uptime);
	}
	linkr_ui_set_field_toned(LINKR_UI_FIELD_SYSTEM, line, LINKR_UI_TONE_NORMAL);
}

#if !IS_ENABLED(CONFIG_LINKR_BLE_BRIDGE_WIFI)
static void update_extra(void)
{
	char qty[12];
	char line[56];
	uint32_t ble_drop = linkr_ble_peer_dropped();
	const char *cause = linkr_watchdog_reset_cause_str();
	bool bad_reset = (strcmp(cause, "watchdog") == 0 ||
			  strcmp(cause, "brownout") == 0 ||
			  strcmp(cause, "cpu lockup") == 0);

	format_quantity(qty, sizeof(qty), ble_drop);
	snprintf(line, sizeof(line), "ble tx %s", qty);
	linkr_ui_set_field_toned(LINKR_UI_FIELD_BLE_DROP, line,
				 ble_drop > 0U ? LINKR_UI_TONE_DANGER :
						 LINKR_UI_TONE_MUTED);

	linkr_ui_set_field_toned(LINKR_UI_FIELD_RESET, cause,
				 bad_reset ? LINKR_UI_TONE_WARN :
					     LINKR_UI_TONE_NORMAL);

	snprintf(line, sizeof(line), "v%s / %s",
		 CONFIG_LINKR_BLE_BRIDGE_FIRMWARE_VERSION, KERNEL_VERSION_STRING);
	linkr_ui_set_field_toned(LINKR_UI_FIELD_FW, line, LINKR_UI_TONE_NORMAL);

	snprintf(line, sizeof(line), "%ux%u %s",
		 (unsigned int)linkr_terminal_cols(), (unsigned int)linkr_terminal_rows(),
		 linkr_terminal_wide() ? "wide" : "narrow");
	linkr_ui_set_field_toned(LINKR_UI_FIELD_GRID, line,
				 linkr_terminal_wide() ? LINKR_UI_TONE_RX :
							 LINKR_UI_TONE_NORMAL);

#if defined(CONFIG_ESP_SPIRAM)
	{
		intptr_t vaddr = 0;
		size_t avail = 0U;
		size_t total_k = esp_psram_get_size() / 1024U;

		if (esp_psram_get_mapped_region(&vaddr, &avail) == ESP_OK) {
			snprintf(line, sizeof(line), "%uK / %uK",
				 (unsigned int)(avail / 1024U), (unsigned int)total_k);
		} else {
			snprintf(line, sizeof(line), "? / %uK", (unsigned int)total_k);
		}
	}
#else
	snprintf(line, sizeof(line), "n/a");
#endif
	linkr_ui_set_field_toned(LINKR_UI_FIELD_PSRAM, line, LINKR_UI_TONE_NORMAL);
}
#endif

static void update_terminal_bar(void)
{
	char rate_text[12];
	char left[32];
	char right[24];

	format_quantity(rate_text, sizeof(rate_text), rx_rate);
	snprintf(left, sizeof(left), "%ux%u  %u",
		 (unsigned int)linkr_terminal_cols(),
		 (unsigned int)linkr_terminal_rows(),
		 (unsigned int)linkr_bridge_uart_baud());
#if IS_ENABLED(CONFIG_CPU_LOAD)
	{
		int load = cpu_load_get_cpu(0U, true);

		snprintf(right, sizeof(right), "%s/s  %d%%", rate_text,
			 load > 0 ? load / 10 : 0);
	}
#else
	snprintf(right, sizeof(right), "%s/s", rate_text);
#endif
	linkr_ui_set_terminal_metrics(left, right,
				      rx_rate > 0U ? LINKR_UI_TONE_RX :
						     LINKR_UI_TONE_MUTED);
}

static enum linkr_ui_tone infer_feedback_tone(const char *text)
{
	if (text[0] == '!' || strstr(text, "failed") != NULL) {
		return LINKR_UI_TONE_DANGER;
	}
	return LINKR_UI_TONE_OK;
}

/* The feedback line is never blank.
 *
 * Priority: pairing countdown > transient action result > idle status.
 */
static void update_feedback(void)
{
	char line[48];
	char cached[sizeof(feedback_msg)];
	bool show_cached = false;
	int32_t pairing = linkr_ble_pairing_remaining_ms();
	uint32_t drops;

	linkr_ui_set_pairing_countdown(pairing);

	if (pairing > 0) {
		snprintf(line, sizeof(line), "pairing window %ds",
			 (int)((pairing + 999) / 1000));
		linkr_ui_set_feedback_toned(line, LINKR_UI_TONE_WARN);
		return;
	}

	k_mutex_lock(&feedback_lock, K_FOREVER);
	if (feedback_until > 0 && k_uptime_get() < feedback_until) {
		memcpy(cached, feedback_msg, sizeof(cached));
		show_cached = true;
	} else {
		feedback_until = 0;
	}
	k_mutex_unlock(&feedback_lock);

	if (show_cached) {
		linkr_ui_set_feedback_toned(cached, infer_feedback_tone(cached));
		return;
	}

	drops = linkr_bridge_drop_count();
	if (drops > 0U) {
		snprintf(line, sizeof(line), "uart dropped %u bytes", drops);
		linkr_ui_set_feedback_toned(line, LINKR_UI_TONE_DANGER);
	} else if (rx_rate > 0U) {
		linkr_ui_set_feedback_toned("rx live | no drops",
					    LINKR_UI_TONE_OK);
	} else {
		linkr_ui_set_feedback_toned("rx idle | no drops",
					    LINKR_UI_TONE_MUTED);
	}
}

/* ---------------------------------------------------------------------- */
/* Work item                                                              */
/* ---------------------------------------------------------------------- */

static void panel_work_handler(struct k_work *work)
{
	uint32_t rx = linkr_bridge_rx_delta();
	uint32_t tx = linkr_bridge_tx_delta();

	ARG_UNUSED(work);

	rx_total += rx;
	tx_total += tx;
	/* The work period is nominally one second, so the raw delta is the rate
	 * in bytes per second. */
	rx_rate = rx;
	tx_rate = tx;

#if IS_ENABLED(CONFIG_LINKR_BLE_BRIDGE_WIFI)
	update_network();
	update_lan();
	update_dav();
#endif
	update_ble();
	update_uart();
	update_counters();
	update_health();
	update_system();
#if !IS_ENABLED(CONFIG_LINKR_BLE_BRIDGE_WIFI)
	update_extra();
#endif
	update_terminal_bar();
	update_feedback();

	(void)k_work_reschedule(&panel_work, K_MSEC(PANEL_PERIOD_MS));
}

/* Apply a requested grid change on the terminal workqueue (serialized with
 * flush_handler() so the grid state and canvas cannot race). */
static void grid_work_handler(struct k_work *work)
{
	char text[32];
	bool wide = atomic_get(&grid_request_wide) != 0;

	ARG_UNUSED(work);

	linkr_terminal_set_wide(wide);
	snprintf(text, sizeof(text), "grid %ux%u %s",
		 (unsigned int)linkr_terminal_cols(),
		 (unsigned int)linkr_terminal_rows(), wide ? "wide" : "narrow");
	linkr_panel_feedback(text);
}

void linkr_panel_request_grid(bool wide)
{
	struct k_work_q *queue = linkr_terminal_workqueue();

	atomic_set(&grid_request_wide, wide ? 1 : 0);
	if (queue != NULL) {
		(void)k_work_submit_to_queue(queue, &grid_work);
	}
}

void linkr_panel_feedback(const char *text)
{
	char copy[sizeof(feedback_msg)];

	if (text == NULL) {
		return;
	}

	k_mutex_lock(&feedback_lock, K_FOREVER);
	snprintk(feedback_msg, sizeof(feedback_msg), "%s", text);
	feedback_until = k_uptime_get() + FEEDBACK_HOLD_MS;
	memcpy(copy, feedback_msg, sizeof(copy));
	k_mutex_unlock(&feedback_lock);

	/* Show it immediately; never hold feedback_lock across lvgl_lock(). */
	linkr_ui_set_feedback_toned(copy, infer_feedback_tone(copy));
}

static int linkr_panel_init(void)
{
	k_work_init(&grid_work, grid_work_handler);
	k_work_init_delayable(&panel_work, panel_work_handler);
	/* First update after one second: the deltas are meaningless before the
	 * bridge has run for a measurable window.
	 */
	(void)k_work_reschedule(&panel_work, K_MSEC(PANEL_PERIOD_MS));
	return 0;
}

/* After linkr_ui_init (91) so every label exists, and after
 * linkr_terminal_init (96) so the terminal bar has a view to describe.
 */
SYS_INIT(linkr_panel_init, APPLICATION, 97);

#else /* !(CONFIG_LINKR_LCD && CONFIG_LVGL) */

void linkr_panel_feedback(const char *text)
{
	ARG_UNUSED(text);
}

void linkr_panel_request_grid(bool wide)
{
	ARG_UNUSED(wide);
}

#endif /* CONFIG_LINKR_LCD && CONFIG_LVGL */
