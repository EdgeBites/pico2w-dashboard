/* handlers.c - HTTP endpoint implementations and route table.
 * Ported from c3dash.c with BLE/OLED/webview/OTA endpoints removed.
 */
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <strings.h>

#include "dash_api.h"
#include "assets.h"

static const char *TAG = "http";

#define MOUNT_POINT "/data"

/* ------------------------------------------------------------------ */
/* Static assets                                                       */
/* ------------------------------------------------------------------ */

static void root_handler(http_req_t *req)
{
    if (asset_web_html_gz_len == 0) {
        resp_set_type(req, "text/html");
        resp_send(req, "<h1>dash2</h1>web.html missing", -1);
        return;
    }
    resp_set_type(req, "text/html");
    if (resp_send(req, (const char *)asset_web_html_gz,
                  (ssize_t)asset_web_html_gz_len) != 0)
        return;
}

static void pinout_handler(http_req_t *req)
{
    if (asset_pinout_webp_len == 0) {
        resp_set_status(req, "404 Not Found");
        resp_send(req, "no pinout image", -1);
        return;
    }
    resp_set_type(req, "image/webp");
    resp_send(req, (const char *)asset_pinout_webp,
              (ssize_t)asset_pinout_webp_len);
}

/* ------------------------------------------------------------------ */
/* GPIO control                                                        */
/* ------------------------------------------------------------------ */

static void bad_req(http_req_t *req, const char *msg)
{
    resp_set_status(req, "400 Bad Request");
    resp_send(req, msg, -1);
}

/* 503 gate for anything touching /data: blocks while the host has the
 * USB drive mounted, and while the volume is offline/broken. */
static bool data_gate(http_req_t *req)
{
    if (br_usb_drive_active()) {
        resp_set_status(req, "503 Service Unavailable");
        resp_send(req, "USB drive attached", -1);
        return true;
    }
    if (!fs_ready()) {
        resp_set_status(req, "503 Service Unavailable");
        resp_send(req,
                  fs_state() == FS_BROKEN ? "fs recovery needed"
                                          : "storage offline",
                  -1);
        return true;
    }
    return false;
}

static void ok_json(http_req_t *req, const char *json)
{
    resp_set_type(req, "application/json");
    resp_send(req, json, -1);
}

static void gpio_handler(http_req_t *req)
{
    char pinstr[8], lvlstr[8];
    if (query_key(req, "pin", pinstr, sizeof(pinstr)) != 0 ||
        query_key(req, "level", lvlstr, sizeof(lvlstr)) != 0) {
        bad_req(req, "need ?pin=N&level=0|1");
        return;
    }
    int pin = atoi(pinstr);
    int level = atoi(lvlstr) ? 1 : 0;
    if (!dash_pin_valid(pin)) {
        bad_req(req, "bad pin");
        return;
    }

    gpio_apply_mode(pin,
                    level ? DASH_GPIO_MODE_OUT_HI : DASH_GPIO_MODE_OUT_LO,
                    0, 1000);
    LOGI(TAG, "GPIO%d -> %d", pin, level);
    ok_json(req, "{\"ok\":1}");
}

static void gpio_reset_handler(http_req_t *req)
{
    char pinstr[8];
    if (query_key(req, "pin", pinstr, sizeof(pinstr)) != 0) {
        bad_req(req, "need ?pin=N");
        return;
    }
    int pin = atoi(pinstr);
    if (!dash_pin_valid(pin)) {
        bad_req(req, "bad pin");
        return;
    }
    gpio_set_mode_state(pin, DASH_GPIO_MODE_INPUT);
    br_gpio_input(pin, true);
    LOGI(TAG, "GPIO%d reset to input", pin);
    ok_json(req, "{\"ok\":1}");
}

static void gpio_mode_handler(http_req_t *req)
{
    char pinstr[8], modestr[16], dutystr[8], freqstr[8];
    if (query_key(req, "pin", pinstr, sizeof(pinstr)) != 0 ||
        query_key(req, "mode", modestr, sizeof(modestr)) != 0) {
        bad_req(req, "need ?pin=N&mode=...");
        return;
    }
    int pin = atoi(pinstr);
    if (!dash_pin_valid(pin)) {
        bad_req(req, "bad pin");
        return;
    }
    int mode = DASH_GPIO_MODE_INPUT;
    if (!strcmp(modestr, "output_lo")) mode = DASH_GPIO_MODE_OUT_LO;
    else if (!strcmp(modestr, "output_hi")) mode = DASH_GPIO_MODE_OUT_HI;
    else if (!strcmp(modestr, "pwm")) mode = DASH_GPIO_MODE_PWM;
    else if (!strcmp(modestr, "adc")) mode = DASH_GPIO_MODE_ADC;

    int duty = 50;
    if (query_key(req, "duty", dutystr, sizeof(dutystr)) == 0) {
        duty = atoi(dutystr);
        if (duty < 0) duty = 0;
        if (duty > 100) duty = 100;
    }
    int freq = 1000;
    if (query_key(req, "freq", freqstr, sizeof(freqstr)) == 0) {
        freq = atoi(freqstr);
        if (freq < 1) freq = 1;
        if (freq > 40000) freq = 40000;
    }

    bool unchanged = gpio_get_mode(pin) == mode &&
                     s_gpio_pwm_duty[pin] == duty &&
                     s_gpio_pwm_freq[pin] == freq;
    if (!unchanged) {
        gpio_apply_mode(pin, mode, duty, freq);
        if (br_usb_drive_active() || !fs_ready()) {
            LOGW(TAG, "pin%d change not persisted (usb=%d fs=%d)", pin, br_usb_drive_active(), fs_state());
        } else {
            config_save_full();
        }
    }

    char resp[160];
    snprintf(resp, sizeof(resp),
             "{\"ok\":1,\"pin\":%d,\"mode\":\"%s\",\"duty\":%d,\"freq\":%d%s}",
             pin, modestr, duty, freq,
             unchanged ? ",\"unchanged\":1"
                       : (br_usb_drive_active() ? ",\"persisted\":0" : ""));
    ok_json(req, resp);
}

/* ------------------------------------------------------------------ */
/* GPIO log config                                                     */
/* ------------------------------------------------------------------ */

static void gpio_log_handler(http_req_t *req)
{
    char val[32];
    if (query_key(req, "pin", val, sizeof(val)) != 0) {
        bad_req(req, "need pin");
        return;
    }
    int pin = atoi(val);
    if (!dash_pin_valid(pin)) {
        bad_req(req, "bad pin");
        return;
    }

    gpio_log_cfg_t *lg = &s_gpio_log[pin];

    if (query_key(req, "enable", val, sizeof(val)) == 0)
        lg->enabled = atoi(val) ? 1 : 0;
    if (query_key(req, "mode", val, sizeof(val)) == 0) {
        lg->mode = atoi(val);
        if (lg->mode < 0 || lg->mode > GPIO_LOG_ADC_THRESH) lg->mode = 0;
    }
    if (query_key(req, "trigger_sec", val, sizeof(val)) == 0)
        lg->trigger_sec = atoi(val);
    if (query_key(req, "trigger_level", val, sizeof(val)) == 0)
        lg->trigger_level = atoi(val) ? 1 : 0;
    if (query_key(req, "adc_threshold", val, sizeof(val)) == 0) {
        lg->adc_threshold = atoi(val);
        if (lg->adc_threshold < 0) lg->adc_threshold = 0;
        if (lg->adc_threshold > 100) lg->adc_threshold = 100;
    }
    if (query_key(req, "adc_greater", val, sizeof(val)) == 0)
        lg->adc_greater = atoi(val) ? 1 : 0;
    if (query_key(req, "trigger_pin", val, sizeof(val)) == 0) {
        lg->trigger_pin = atoi(val);
        if (!dash_pin_valid(lg->trigger_pin) && lg->trigger_pin != -1)
            lg->trigger_pin = -1;
    }
    if (query_key(req, "max_entries", val, sizeof(val)) == 0) {
        lg->max_entries = atoi(val);
        if (lg->max_entries < 1) lg->max_entries = 1;
    }
    if (query_key(req, "freq_ms", val, sizeof(val)) == 0) {
        lg->freq_ms = atoi(val);
        if (lg->freq_ms < 10) lg->freq_ms = 10;
    }

    if (br_usb_drive_active() || !fs_ready()) {
        LOGW(TAG, "pin%d log config not persisted (usb=%d fs=%d)", pin, br_usb_drive_active(), fs_state());
    } else {
        config_save_full();
    }
    if (lg->enabled && lg->mode != GPIO_LOG_DISABLED) gpio_log_start();

    char resp[256];
    snprintf(resp, sizeof(resp),
             "{\"ok\":1,\"pin\":%d,\"enable\":%d,\"mode\":%d,"
             "\"trigger_sec\":%d,\"trigger_level\":%d,\"adc_threshold\":%d,"
             "\"adc_greater\":%d,\"trigger_pin\":%d,\"max_entries\":%d,"
             "\"freq_ms\":%d}",
             pin, lg->enabled, lg->mode, lg->trigger_sec, lg->trigger_level,
             lg->adc_threshold, lg->adc_greater, lg->trigger_pin,
             lg->max_entries, lg->freq_ms);
    ok_json(req, resp);
}

/* ------------------------------------------------------------------ */
/* Config GET/SAVE                                                     */
/* ------------------------------------------------------------------ */

static uint32_t parse_ip_str(const char *s) { return dash_parse_ip(s); }

static void config_get_handler(http_req_t *req)
{
    static char buf[8192];
    int n = snprintf(buf, sizeof(buf),
        "{\"refresh_ms\":%d,\"serial_log\":%d,\"web_log\":%d,"
        "\"webshell\":%d,\"usb_msc\":%d,\"cpu_mhz\":%lu,\"vreg_mv\":%u,\"wifi\":[",
        s_cfg.refresh_ms, s_cfg.serial_log ? 1 : 0,
        s_cfg.web_log ? 1 : 0, s_cfg.webshell_enable ? 1 : 0,
        s_cfg.usb_msc ? 1 : 0, (unsigned long)s_cfg.cpu_mhz, (unsigned int)s_cfg.vreg_mv);
    for (int i = 0; i < s_cfg.wifi_count && n < (int)sizeof(buf); i++) {
        char ip_str[16] = "";
        if (s_cfg.wifi[i].ip) {
            uint32_t ip = s_cfg.wifi[i].ip;
            snprintf(ip_str, sizeof(ip_str), "%u.%u.%u.%u",
                     ip & 0xff, (ip >> 8) & 0xff, (ip >> 16) & 0xff,
                     (ip >> 24) & 0xff);
        }
        n += snprintf(buf + n, sizeof(buf) - n,
                      "%s{\"ssid\":\"%s\",\"pass\":\"%s\",\"ip\":\"%s\"}",
                      i ? "," : "", s_cfg.wifi[i].ssid, s_cfg.wifi[i].pass,
                      ip_str);
    }
    if (n >= (int)sizeof(buf) - 2) n = (int)sizeof(buf) - 3;
    n += snprintf(buf + n, sizeof(buf) - n, "],\"usb_hid\":%d,\"hid_active\":%d,\"hid_running\":%d,\"hid_count\":%d,\"hid_profiles\":[",
                   s_cfg.usb_hid ? 1 : 0, (int)s_cfg.hid_active, s_cfg.hid_running ? 1 : 0, s_cfg.hid_count);
    for (int p = 0; p < s_cfg.hid_count && p < CFG_HID_MAX_PROFILES && n < (int)sizeof(buf) - 64; p++) {
        n += snprintf(buf + n, sizeof(buf) - n, "%s{\"count\":%d,\"delay_ms\":[",
                       p ? "," : "", s_cfg.hid_profiles[p].count);
        for (int k = 0; k < s_cfg.hid_profiles[p].count && k < CFG_HID_MAX_KEYS && n < (int)sizeof(buf) - 32; k++) {
            n += snprintf(buf + n, sizeof(buf) - n, "%s%d",
                           k ? "," : "", s_cfg.hid_profiles[p].delay_ms[k]);
        }
        n += snprintf(buf + n, sizeof(buf) - n, "],\"key\":[");
        for (int k = 0; k < s_cfg.hid_profiles[p].count && k < CFG_HID_MAX_KEYS && n < (int)sizeof(buf) - 32; k++) {
            n += snprintf(buf + n, sizeof(buf) - n, "%s%d",
                           k ? "," : "", s_cfg.hid_profiles[p].key[k]);
        }
        n += snprintf(buf + n, sizeof(buf) - n, "]}");
    }
    if (n >= (int)sizeof(buf) - 2) n = (int)sizeof(buf) - 3;
    n += snprintf(buf + n, sizeof(buf) - n, "],\"hid_periodic\":%d,\"hid_periodic_active\":%d,\"hid_periodic_count\":%d,\"hid_seq_rnd_pct\":%d,\"hid_per_rnd_pct\":%d,\"hid_pressed_ms\":%d,\"hid_periodic_profiles\":[",
                   s_cfg.hid_periodic ? 1 : 0, (int)s_cfg.hid_periodic_active, s_cfg.hid_periodic_count,
                   (int)s_cfg.hid_seq_rnd_pct, (int)s_cfg.hid_per_rnd_pct, (int)s_cfg.hid_pressed_ms);
    for (int p = 0; p < s_cfg.hid_periodic_count && p < CFG_HID_MAX_PROFILES && n < (int)sizeof(buf) - 64; p++) {
        n += snprintf(buf + n, sizeof(buf) - n, "%s{\"count\":%d,\"period_ms\":[",
                       p ? "," : "", s_cfg.hid_periodic_profiles[p].count);
        for (int k = 0; k < s_cfg.hid_periodic_profiles[p].count && k < CFG_HID_MAX_KEYS && n < (int)sizeof(buf) - 32; k++) {
            n += snprintf(buf + n, sizeof(buf) - n, "%s%lu",
                           k ? "," : "", (unsigned long)s_cfg.hid_periodic_profiles[p].period_ms[k]);
        }
        n += snprintf(buf + n, sizeof(buf) - n, "],\"key\":[");
        for (int k = 0; k < s_cfg.hid_periodic_profiles[p].count && k < CFG_HID_MAX_KEYS && n < (int)sizeof(buf) - 32; k++) {
            n += snprintf(buf + n, sizeof(buf) - n, "%s%d",
                           k ? "," : "", s_cfg.hid_periodic_profiles[p].key[k]);
        }
        n += snprintf(buf + n, sizeof(buf) - n, "]}");
    }
    if (n >= (int)sizeof(buf) - 2) n = (int)sizeof(buf) - 3;
    n += snprintf(buf + n, sizeof(buf) - n, "]}");
    resp_set_type(req, "application/json");
    resp_send(req, buf, n);
}

static void config_save_handler(http_req_t *req)
{
    if (data_gate(req)) return;
    static char qbuf[1024];
    size_t total = 0;
    for (;;) {
        int recv = body_recv(req, qbuf + total, sizeof(qbuf) - 1 - total);
        if (recv <= 0) break;
        total += (size_t)recv;
        if (total >= sizeof(qbuf) - 1) break;
    }
    qbuf[total] = '\0';

    http_req_t fake;   /* reuse query parser on the form body */
    memset(&fake, 0, sizeof(fake));
    snprintf(fake.query, sizeof(fake.query), "%s", qbuf);

    char val[160];
    if (query_key(&fake, "refresh_ms", val, sizeof(val)) == 0) {
        s_cfg.refresh_ms = atoi(val);
        if (s_cfg.refresh_ms < 200) s_cfg.refresh_ms = 200;
    }
    if (query_key(&fake, "serial_log", val, sizeof(val)) == 0)
        s_cfg.serial_log = atoi(val) != 0;
    if (query_key(&fake, "web_log", val, sizeof(val)) == 0) {
        s_cfg.web_log = atoi(val) != 0;
        log_ring_set(s_cfg.web_log);
    }
    if (query_key(&fake, "webshell", val, sizeof(val)) == 0)
        s_cfg.webshell_enable = atoi(val) != 0;

    if (query_key(&fake, "cpu_mhz", val, sizeof(val)) == 0) {
        long m = atol(val);
        if (m >= 48 && m <= 600) s_cfg.cpu_mhz = (uint32_t)m;
    }
    if (query_key(&fake, "vreg_mv", val, sizeof(val)) == 0) {
        long v = atol(val);
        if (v >= 800 && v <= 1300) s_cfg.vreg_mv = (uint16_t)v;
    }

    /* wifi slots: wifiN_ssid / wifiN_pass / wifiN_ip and legacy wifiN=... */
    for (int i = 0; i < CFG_WIFI_MAX; i++) {
        char key[20];
        snprintf(key, sizeof(key), "wifi%d_ssid", i);
        if (query_key(&fake, key, val, sizeof(val)) == 0 && val[0]) {
            if (i >= s_cfg.wifi_count) s_cfg.wifi_count = i + 1;
            snprintf(s_cfg.wifi[i].ssid, sizeof(s_cfg.wifi[i].ssid), "%s", val);
            snprintf(key, sizeof(key), "wifi%d_pass", i);
            if (query_key(&fake, key, val, sizeof(val)) == 0)
                snprintf(s_cfg.wifi[i].pass, sizeof(s_cfg.wifi[i].pass),
                         "%s", val);
            snprintf(key, sizeof(key), "wifi%d_ip", i);
            if (query_key(&fake, key, val, sizeof(val)) == 0 && val[0]) {
                s_cfg.wifi[i].ip = parse_ip_str(val);
                if (s_cfg.wifi[i].ip) {
                    uint32_t ip = s_cfg.wifi[i].ip;
                    s_cfg.wifi[i].gw = (ip & 0x00FFFFFFu) | (1u << 24);
                    s_cfg.wifi[i].nm = 0x00FFFFFFu;
                }
            }
        }
        snprintf(key, sizeof(key), "wifi%d", i);
        if (query_key(&fake, key, val, sizeof(val)) == 0 && val[0]) {
            if (i >= s_cfg.wifi_count) s_cfg.wifi_count = i + 1;
            config_wifi_parse_line(val, &s_cfg.wifi[i]);
        }
    }
    if (query_key(&fake, "wifi_count", val, sizeof(val)) == 0) {
        int c = atoi(val);
        if (c >= 0 && c <= CFG_WIFI_MAX) s_cfg.wifi_count = c;
    }

    /* USB HID emulation */
    if (query_key(&fake, "usb_hid", val, sizeof(val)) == 0)
        s_cfg.usb_hid = atoi(val) != 0;
    if (query_key(&fake, "hid_active", val, sizeof(val)) == 0) {
        int v = atoi(val);
        s_cfg.hid_active = (v >= 0 && v < CFG_HID_MAX_PROFILES) ? (int8_t)v : -1;
    }
    if (query_key(&fake, "hid_running", val, sizeof(val)) == 0)
        s_cfg.hid_running = atoi(val) != 0;
    if (query_key(&fake, "hid_count", val, sizeof(val)) == 0) {
        int c = atoi(val);
        if (c >= 0 && c <= CFG_HID_MAX_PROFILES) s_cfg.hid_count = c;
    }
    for (int p = 0; p < CFG_HID_MAX_PROFILES; p++) {
        char key[32];
        snprintf(key, sizeof(key), "hid_p%d_count", p);
        if (query_key(&fake, key, val, sizeof(val)) == 0) {
            int v = atoi(val);
            s_cfg.hid_profiles[p].count = (v >= 0 && v <= CFG_HID_MAX_KEYS) ? (uint8_t)v : 0;
        }
        for (int k = 0; k < CFG_HID_MAX_KEYS; k++) {
            snprintf(key, sizeof(key), "hid_p%d_k%d_delay", p, k);
            if (query_key(&fake, key, val, sizeof(val)) == 0) {
                long v = atol(val);
                s_cfg.hid_profiles[p].delay_ms[k] = (v >= 0) ? (uint32_t)v : 0;
            }
            snprintf(key, sizeof(key), "hid_p%d_k%d_key", p, k);
            if (query_key(&fake, key, val, sizeof(val)) == 0) {
                int v = atoi(val);
                s_cfg.hid_profiles[p].key[k] = (v >= 0 && v <= 255) ? (uint8_t)v : 0;
            }
        }
    }

    /* Periodic HID profiles */
    if (query_key(&fake, "hid_periodic", val, sizeof(val)) == 0)
        s_cfg.hid_periodic = atoi(val) != 0;
    if (query_key(&fake, "hid_seq_rnd_pct", val, sizeof(val)) == 0) {
        int v = atoi(val);
        s_cfg.hid_seq_rnd_pct = (v >= 0 && v <= 30) ? (uint8_t)v : 10;
    }
    if (query_key(&fake, "hid_per_rnd_pct", val, sizeof(val)) == 0) {
        int v = atoi(val);
        s_cfg.hid_per_rnd_pct = (v >= 0 && v <= 10) ? (uint8_t)v : 1;
    }
    if (query_key(&fake, "hid_pressed_ms", val, sizeof(val)) == 0) {
        int v = atoi(val);
        s_cfg.hid_pressed_ms = (v >= 0 && v <= 5000) ? (uint16_t)v : 10;
    }
    if (query_key(&fake, "hid_periodic_active", val, sizeof(val)) == 0) {
        int v = atoi(val);
        s_cfg.hid_periodic_active = (v >= 0 && v < CFG_HID_MAX_PROFILES) ? (int8_t)v : -1;
    }
    if (query_key(&fake, "hid_periodic_count", val, sizeof(val)) == 0) {
        int c = atoi(val);
        if (c >= 0 && c <= CFG_HID_MAX_PROFILES) s_cfg.hid_periodic_count = c;
    }
    for (int p = 0; p < CFG_HID_MAX_PROFILES; p++) {
        char key[32];
        snprintf(key, sizeof(key), "hid_periodic_p%d_count", p);
        if (query_key(&fake, key, val, sizeof(val)) == 0) {
            int v = atoi(val);
            s_cfg.hid_periodic_profiles[p].count = (v >= 0 && v <= CFG_HID_MAX_KEYS) ? (uint8_t)v : 0;
        }
        for (int k = 0; k < CFG_HID_MAX_KEYS; k++) {
            snprintf(key, sizeof(key), "hid_periodic_p%d_k%d_period", p, k);
            if (query_key(&fake, key, val, sizeof(val)) == 0) {
                long v = atol(val);
                s_cfg.hid_periodic_profiles[p].period_ms[k] = (v >= 0) ? (uint32_t)v : 0;
            }
            snprintf(key, sizeof(key), "hid_periodic_p%d_k%d_key", p, k);
            if (query_key(&fake, key, val, sizeof(val)) == 0) {
                int v = atoi(val);
                s_cfg.hid_periodic_profiles[p].key[k] = (v >= 0 && v <= 255) ? (uint8_t)v : 0;
            }
        }
    }

    config_save_full();
    ok_json(req, "{\"ok\":1}");
}

/* ------------------------------------------------------------------ */
/* CPU Frequency & VREG control                                        */
/* ------------------------------------------------------------------ */

static void cpu_freq_handler(http_req_t *req)
{
    char val[16];
    if (query_key(req, "mhz", val, sizeof(val)) != 0) {
        bad_req(req, "need ?mhz=N");
        return;
    }
    uint32_t mhz = (uint32_t)strtoul(val, NULL, 10);
    if (mhz < 48 || mhz > 600) {
        ok_json(req, "{\"ok\":0,\"err\":\"out of range 48-600\"}");
        return;
    }
    bool ok = br_cpu_set_mhz(mhz);
    if (ok) s_cfg.cpu_mhz = mhz;
    char resp[64];
    snprintf(resp, sizeof(resp), "{\"ok\":%d}", ok ? 1 : 0);
    ok_json(req, resp);
}

static void vreg_handler(http_req_t *req)
{
    char val[16];
    if (query_key(req, "mv", val, sizeof(val)) != 0) {
        bad_req(req, "need ?mv=N");
        return;
    }
    uint16_t mv = (uint16_t)strtoul(val, NULL, 10);
    if (mv < 800 || mv > 1300) {
        ok_json(req, "{\"ok\":0,\"err\":\"out of range 800-1300\"}");
        return;
    }
    bool ok = br_vreg_set_mv(mv);
    if (ok) s_cfg.vreg_mv = mv;
    char resp[64];
    snprintf(resp, sizeof(resp), "{\"ok\":%d}", ok ? 1 : 0);
    ok_json(req, resp);
}

/* ------------------------------------------------------------------ */
/* File storage                                                        */
/* ------------------------------------------------------------------ */

typedef struct {
    http_req_t *req;
    bool first;
} list_ctx_t;

static void files_list_cb(const char *name, size_t size, void *ud)
{
    list_ctx_t *ctx = (list_ctx_t *)ud;
    char entry[176];
    int n = snprintf(entry, sizeof(entry), "%s{\"n\":\"%s\",\"s\":%lu}",
                     ctx->first ? "" : ",", name, (unsigned long)size);
    if (n > 0 && resp_send_chunk(ctx->req, entry, n) != 0) return;
    ctx->first = false;
}

static void files_list_handler(http_req_t *req)
{
    if (data_gate(req)) return;
    resp_set_type(req, "application/json");
    list_ctx_t ctx = { req, true };
    resp_send_chunk(req, "[", 1);
    br_fs_list(MOUNT_POINT, files_list_cb, &ctx);
    resp_send_chunk(req, "]", 1);
    resp_send_chunk(req, NULL, 0);
}

static const char *guess_type(const char *name)
{
    const char *ext = strrchr(name, '.');
    if (!ext) return "application/octet-stream";
    if (!strcasecmp(ext, ".txt")) return "text/plain";
    if (!strcasecmp(ext, ".html") || !strcasecmp(ext, ".htm")) return "text/html";
    if (!strcasecmp(ext, ".json")) return "application/json";
    if (!strcasecmp(ext, ".csv")) return "text/csv";
    return "application/octet-stream";
}

static void files_read_handler(http_req_t *req)
{
    if (data_gate(req)) return;
    char name[64] = {0};
    query_key(req, "name", name, sizeof(name));
    if (name[0] == '\0') {
        files_list_handler(req);
        return;
    }
    if (strstr(name, "..") || strchr(name, '/') || strchr(name, '\\')) {
        bad_req(req, "bad filename");
        return;
    }
    char path[300];
    snprintf(path, sizeof(path), MOUNT_POINT "/%s", name);
    FILE *f = fopen(path, "r");
    if (!f) {
        resp_set_status(req, "404 Not Found");
        resp_send(req, "file not found", -1);
        return;
    }
    resp_set_type(req, guess_type(name));
    char buf[512];
    size_t n;
    while ((n = fread(buf, 1, sizeof(buf), f)) > 0) {
        if (resp_send_chunk(req, buf, (ssize_t)n) != 0) break;
    }
    fclose(f);
    resp_send_chunk(req, NULL, 0);
}

static void files_write_handler(http_req_t *req)
{
    if (data_gate(req)) return;
    char name[64] = {0};
    query_key(req, "name", name, sizeof(name));
    if (name[0] == '\0') {
        bad_req(req, "need ?name=filename");
        return;
    }
    if (strstr(name, "..") || strchr(name, '/') || strchr(name, '\\')) {
        bad_req(req, "bad filename");
        return;
    }
    char path[300];
    snprintf(path, sizeof(path), MOUNT_POINT "/%s", name);
    FILE *f = fopen(path, "w");
    if (!f) {
        resp_set_status(req, "500 Internal Server Error");
        resp_send(req, "open failed", -1);
        return;
    }
    char buf[512];
    long total = 0;
    int recv;
    while ((recv = body_recv(req, buf, sizeof(buf))) > 0) {
        size_t written = fwrite(buf, 1, (size_t)recv, f);
        if (written != (size_t)recv) {
            LOGE(TAG, "fwrite failed");
            break;
        }
        total += recv;
    }
    fclose(f);
    LOGI(TAG, "wrote %s (%ld bytes)", path, total);
    char resp[64];
    snprintf(resp, sizeof(resp), "{\"ok\":1,\"size\":%ld}", total);
    ok_json(req, resp);
}

static void files_delete_handler(http_req_t *req)
{
    if (data_gate(req)) return;
    char name[64] = {0};
    query_key(req, "name", name, sizeof(name));
    if (name[0] == '\0') {
        bad_req(req, "need ?name=filename");
        return;
    }
    if (strstr(name, "..") || strchr(name, '/') || strchr(name, '\\')) {
        bad_req(req, "bad filename");
        return;
    }
    char path[300];
    snprintf(path, sizeof(path), MOUNT_POINT "/%s", name);
    if (remove(path) != 0) {
        resp_set_status(req, "404 Not Found");
        resp_send(req, "not found", -1);
        return;
    }
    LOGI(TAG, "deleted %s", path);
    ok_json(req, "{\"ok\":1}");
}

static void storage_handler(http_req_t *req)
{
    resp_redirect(req, "/#storage");
}

/* ------------------------------------------------------------------ */
/* Log ring + reset                                                    */
/* ------------------------------------------------------------------ */

static void log_handler(http_req_t *req)
{
    resp_set_type(req, "text/plain; charset=utf-8");

    char v[16];
    uint32_t since = 0;
    if (query_key(req, "since", v, sizeof(v)) == 0)
        since = (uint32_t)strtoul(v, NULL, 10);

    uint32_t total = log_ring_last_seq();
    if (total == 0) {
        snprintf(req->extra_hdr, sizeof(req->extra_hdr), "X-Log-Last: 0\r\n");
        resp_send_chunk(req, NULL, 0);
        return;
    }
    uint32_t cap = 128;
    uint32_t start_seq = total >= cap ? total - cap + 1 : 1;
    uint32_t last = total;
    uint32_t from = since + 1;
    if (from < start_seq) from = start_seq;
    if (from > total) from = total + 1;

    snprintf(req->extra_hdr, sizeof(req->extra_hdr), "X-Log-Last: %lu\r\n",
             (unsigned long)last);

    char out[320];
    for (uint32_t seq = from; seq <= total; seq++) {
        size_t n = log_ring_get(seq, out, sizeof(out) - 2);
        if (n == 0) continue;
        if (out[n - 1] != '\n') out[n++] = '\n';
        if (resp_send_chunk(req, out, (ssize_t)n) != 0) break;
    }
    resp_send_chunk(req, NULL, 0);
}

static volatile bool s_reboot_pending = false;

bool br_reboot_is_pending(void) {
    if (s_reboot_pending) { s_reboot_pending = false; return true; }
    return false;
}

static void reset_handler(http_req_t *req)
{
    resp_set_type(req, "application/json");
    resp_send(req, "{\"ok\":1,\"msg\":\"restarting\"}", -1);
    s_reboot_pending = true;
}

/* Recovery: watchdog-guarded reformat of the /data volume.
 * Deliberately allowed while offline/broken - that's its purpose. */
static void storage_reset_handler(http_req_t *req)
{
    if (br_usb_drive_active()) {
        resp_set_status(req, "503 Service Unavailable");
        resp_send(req, "USB drive attached", -1);
        return;
    }
    resp_set_type(req, "application/json");
    if (storage_reset_fs()) {
        resp_send(req, "{\"ok\":1,\"msg\":\"filesystem reformatted\"}", -1);
    } else {
        resp_set_status(req, "500 Internal Server Error");
        resp_send(req, "{\"ok\":0,\"msg\":\"reformat failed\"}", -1);
    }
}

/* ------------------------------------------------------------------ */
/* JS log bridge — webpage -> log_ring/dmesg (like shell, webshell gate)*/
/* ------------------------------------------------------------------ */

static void js_log_handler(http_req_t *req)
{
    if (!s_cfg.webshell_enable) {
        resp_set_status(req, "404 Not Found");
        resp_send(req, "not found", -1);
        return;
    }
    // rate limit: 500ms
    static uint32_t last_ms = 0;
    uint32_t now = br_millis();
    if (now - last_ms < 500 && last_ms != 0) {
        resp_set_type(req, "text/plain");
        resp_send(req, "throttled", -1);
        return;
    }
    last_ms = now;
    char buf[512] = {0};
    size_t total = 0;
    // support query ?msg= and body
    if (query_key(req, "msg", buf, sizeof(buf)) == 0 && buf[0]) {
        total = strlen(buf);
    } else {
        for (;;) {
            int r = body_recv(req, buf + total, sizeof(buf)-1-total);
            if (r <= 0) break;
            total += (size_t)r;
            if (total >= sizeof(buf)-1) break;
        }
        buf[total] = '\0';
        while (total && (buf[total-1]=='\n' || buf[total-1]=='\r' || buf[total-1]==' ' || buf[total-1]=='\t')) buf[--total]='\0';
        char *p = buf;
        while (*p==' ' || *p=='\t') p++;
        if (p != buf) memmove(buf, p, strlen(p)+1);
    }
    if (!buf[0]) {
        resp_set_type(req, "text/plain");
        resp_send(req, "empty", -1);
        return;
    }
    // sanitize to single line (strip \r\n, limit 200)
    for (size_t i=0; buf[i]; i++) if (buf[i]=='\n' || buf[i]=='\r') buf[i]=' ';
    buf[200] = '\0';
    LOGI("web", "%s", buf);
    resp_set_type(req, "text/plain");
    resp_send(req, "ok", -1);
}

/* ------------------------------------------------------------------ */
/* Web shell                                                           */
/* ------------------------------------------------------------------ */

static void shell_run_and_reply(http_req_t *req, const char *cmdline)
{
    static char out[SHELL_BUF_SIZE];
    webshell_run(cmdline, out, sizeof(out));
    resp_set_type(req, "text/plain; charset=utf-8");
    resp_send(req, out, -1);
}

static void shell_get_handler(http_req_t *req)
{
    char cmd_raw[256] = {0};
    if (query_key(req, "cmd", cmd_raw, sizeof(cmd_raw)) != 0 || !cmd_raw[0]) {
        resp_set_type(req, "text/plain; charset=utf-8");
        resp_send(req, "Usage: /shell?cmd=help\nPOST body also supported.\n",
                  -1);
        return;
    }
    shell_run_and_reply(req, cmd_raw);
}

static void shell_post_handler(http_req_t *req)
{
    static char buf[256];
    size_t total = 0;
    for (;;) {
        int recv = body_recv(req, buf + total, sizeof(buf) - 1 - total);
        if (recv <= 0) break;
        total += (size_t)recv;
        if (total >= sizeof(buf) - 1) break;
    }
    buf[total] = '\0';
    while (total > 0 && (buf[total - 1] == '\n' || buf[total - 1] == '\r' ||
                         buf[total - 1] == ' ' || buf[total - 1] == '\t'))
        buf[--total] = '\0';
    shell_run_and_reply(req, buf);
}

static void config_apply_handler(http_req_t *req)
{
    if (data_gate(req)) return;
    static char qbuf[1024];
    size_t total = 0;
    for (;;) {
        int recv = body_recv(req, qbuf + total, sizeof(qbuf) - 1 - total);
        if (recv <= 0) break;
        total += (size_t)recv;
        if (total >= sizeof(qbuf) - 1) break;
    }
    qbuf[total] = '\0';

    http_req_t fake;
    memset(&fake, 0, sizeof(fake));
    snprintf(fake.query, sizeof(fake.query), "%s", qbuf);

    char val[160];
    if (query_key(&fake, "hid_active", val, sizeof(val)) == 0) {
        int v = atoi(val);
        s_cfg.hid_active = (v >= 0 && v < CFG_HID_MAX_PROFILES) ? (int8_t)v : -1;
    }
    if (query_key(&fake, "hid_running", val, sizeof(val)) == 0)
        s_cfg.hid_running = atoi(val) != 0;
    if (query_key(&fake, "hid_count", val, sizeof(val)) == 0) {
        int c = atoi(val);
        if (c >= 0 && c <= CFG_HID_MAX_PROFILES) s_cfg.hid_count = c;
    }
    for (int p = 0; p < CFG_HID_MAX_PROFILES; p++) {
        char key[32];
        snprintf(key, sizeof(key), "hid_p%d_count", p);
        if (query_key(&fake, key, val, sizeof(val)) == 0) {
            int v = atoi(val);
            s_cfg.hid_profiles[p].count = (v >= 0 && v <= CFG_HID_MAX_KEYS) ? (uint8_t)v : 0;
        }
        for (int k = 0; k < CFG_HID_MAX_KEYS; k++) {
            snprintf(key, sizeof(key), "hid_p%d_k%d_delay", p, k);
            if (query_key(&fake, key, val, sizeof(val)) == 0) {
                long v = atol(val);
                s_cfg.hid_profiles[p].delay_ms[k] = (v >= 0) ? (uint32_t)v : 0;
            }
            snprintf(key, sizeof(key), "hid_p%d_k%d_key", p, k);
            if (query_key(&fake, key, val, sizeof(val)) == 0) {
                int v = atoi(val);
                s_cfg.hid_profiles[p].key[k] = (v >= 0 && v <= 255) ? (uint8_t)v : 0;
            }
        }
    }

    if (query_key(&fake, "hid_periodic", val, sizeof(val)) == 0)
        s_cfg.hid_periodic = atoi(val) != 0;
    if (query_key(&fake, "hid_seq_rnd_pct", val, sizeof(val)) == 0) {
        int v = atoi(val);
        s_cfg.hid_seq_rnd_pct = (v >= 0 && v <= 30) ? (uint8_t)v : 10;
    }
    if (query_key(&fake, "hid_per_rnd_pct", val, sizeof(val)) == 0) {
        int v = atoi(val);
        s_cfg.hid_per_rnd_pct = (v >= 0 && v <= 10) ? (uint8_t)v : 1;
    }
    if (query_key(&fake, "hid_pressed_ms", val, sizeof(val)) == 0) {
        int v = atoi(val);
        s_cfg.hid_pressed_ms = (v >= 0 && v <= 5000) ? (uint16_t)v : 10;
    }
    if (query_key(&fake, "hid_periodic_active", val, sizeof(val)) == 0) {
        int v = atoi(val);
        s_cfg.hid_periodic_active = (v >= 0 && v < CFG_HID_MAX_PROFILES) ? (int8_t)v : -1;
    }
    if (query_key(&fake, "hid_periodic_count", val, sizeof(val)) == 0) {
        int c = atoi(val);
        if (c >= 0 && c <= CFG_HID_MAX_PROFILES) s_cfg.hid_periodic_count = c;
    }
    for (int p = 0; p < CFG_HID_MAX_PROFILES; p++) {
        char key[32];
        snprintf(key, sizeof(key), "hid_periodic_p%d_count", p);
        if (query_key(&fake, key, val, sizeof(val)) == 0) {
            int v = atoi(val);
            s_cfg.hid_periodic_profiles[p].count = (v >= 0 && v <= CFG_HID_MAX_KEYS) ? (uint8_t)v : 0;
        }
        for (int k = 0; k < CFG_HID_MAX_KEYS; k++) {
            snprintf(key, sizeof(key), "hid_periodic_p%d_k%d_period", p, k);
            if (query_key(&fake, key, val, sizeof(val)) == 0) {
                long v = atol(val);
                s_cfg.hid_periodic_profiles[p].period_ms[k] = (v >= 0) ? (uint32_t)v : 0;
            }
            snprintf(key, sizeof(key), "hid_periodic_p%d_k%d_key", p, k);
            if (query_key(&fake, key, val, sizeof(val)) == 0) {
                int v = atoi(val);
                s_cfg.hid_periodic_profiles[p].key[k] = (v >= 0 && v <= 255) ? (uint8_t)v : 0;
            }
        }
    }

    ok_json(req, "{\"ok\":1}");
}

/* ------------------------------------------------------------------ */
/* Routing                                                             */
/* ------------------------------------------------------------------ */

typedef struct {
    const char *uri;
    int method;
    http_handler_fn fn;
} route_t;

static const route_t s_routes[] = {
    { "/",          HTTP_GET,    root_handler },
    { "/api",       HTTP_GET,    api_send_json },
    { "/config",    HTTP_GET,    config_get_handler },
    { "/config_save", HTTP_POST, config_save_handler },
    { "/config_apply", HTTP_POST, config_apply_handler },
    { "/gpio",      HTTP_GET,    gpio_handler },
    { "/gpio_reset", HTTP_GET,   gpio_reset_handler },
    { "/gpio_mode", HTTP_GET,    gpio_mode_handler },
    { "/gpio_log",  HTTP_GET,    gpio_log_handler },
    { "/files",     HTTP_GET,    files_read_handler },
    { "/files",     HTTP_DELETE, files_delete_handler },
    { "/upload",    HTTP_PUT,    files_write_handler },
    { "/log",       HTTP_GET,    log_handler },
    { "/js_log",    HTTP_GET,    js_log_handler },
    { "/js_log",    HTTP_POST,   js_log_handler },
    { "/cpu_freq",  HTTP_POST,   cpu_freq_handler },
    { "/vreg",      HTTP_POST,   vreg_handler },
    { "/reset",     HTTP_POST,   reset_handler },
    { "/storage_reset_fs", HTTP_POST, storage_reset_handler },
    { "/storage",   HTTP_GET,    storage_handler },
    { "/pinout.webp", HTTP_GET,  pinout_handler },
    { NULL, 0, NULL },
};

static const route_t s_shell_routes[] = {
    { "/shell", HTTP_GET,  shell_get_handler },
    { "/shell", HTTP_POST, shell_post_handler },
    { NULL, 0, NULL },
};

void routes_dispatch(http_req_t *req)
{
    for (const route_t *r = s_routes; r->uri; r++) {
        if (req->method == r->method && !strcmp(req->uri, r->uri)) {
            r->fn(req);
            return;
        }
    }
    for (const route_t *r = s_shell_routes; r->uri; r++) {
        if (req->method == r->method && !strcmp(req->uri, r->uri)) {
            if (!s_cfg.webshell_enable) {
                resp_set_status(req, "404 Not Found");
                resp_send(req, "not found", -1);
                return;
            }
            r->fn(req);
            return;
        }
    }
    resp_set_status(req, "404 Not Found");
    resp_send(req, "not found", -1);
}
