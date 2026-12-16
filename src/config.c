/* config.c - /data/config.txt load/save.
 * Ported from c3dash config_load()/config_save_full() with OLED, BLE and
 * OTA keys dropped. Unknown keys are preserved on save (forward compat).
 */
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <stdarg.h>

#include "dash_api.h"

static const char *TAG = "config";

#define MOUNT_POINT "/data"
#define CFG_SAVE_MAX_LINES 256

gpio_log_cfg_t s_gpio_log[MAX_PIN_LOG];
gpio_log_state_t s_gpio_log_state[MAX_PIN_LOG];

static uint32_t parse_ip(const char *s)
{
    unsigned a, b, c, d;
    if (sscanf(s, "%u.%u.%u.%u", &a, &b, &c, &d) != 4) return 0;
    if (a > 255 || b > 255 || c > 255 || d > 255) return 0;
    return a | (b << 8) | (c << 16) | ((uint32_t)d << 24);
}

uint32_t dash_parse_ip(const char *s) { return parse_ip(s); }

void config_wifi_parse_line(char *val, wifi_net_t *e)
{
    memset(e, 0, sizeof(*e));
    char *c1 = strchr(val, ',');
    if (!c1) {
        snprintf(e->ssid, sizeof(e->ssid), "%s", val);
        return;
    }
    *c1 = '\0';
    snprintf(e->ssid, sizeof(e->ssid), "%s", val);
    char *c2 = strchr(c1 + 1, ',');
    if (c2) {
        *c2 = '\0';
        snprintf(e->pass, sizeof(e->pass), "%s", c1 + 1);
        e->ip = parse_ip(c2 + 1);
    } else {
        snprintf(e->pass, sizeof(e->pass), "%s", c1 + 1);
    }
    if (e->ip) {
        uint32_t ip = e->ip;
        e->gw = (ip & 0x00FFFFFFu) | (1u << 24);
        e->nm = 0x00FFFFFFu;   /* 255.255.255.0 */
    }
}

void gpio_log_defaults(void);

void config_load(void)
{
    gpio_log_defaults();
    FILE *f = fopen(MOUNT_POINT "/config.txt", "r");
    if (!f) {
        LOGI(TAG, "no config.txt, using defaults");
        return;
    }
    LOGI(TAG, "loading config.txt");
    char line[512];
    while (fgets(line, sizeof(line), f)) {
        line[strcspn(line, "\r\n")] = '\0';
        if (line[0] == '#' || line[0] == '\0') continue;
        char *eq = strchr(line, '=');
        if (!eq) continue;
        *eq = '\0';
        char *key = line;
        char *val = eq + 1;

        if (strcmp(key, "refresh_ms") == 0) {
            s_cfg.refresh_ms = atoi(val);
            if (s_cfg.refresh_ms < 200) s_cfg.refresh_ms = 200;
        } else if (strcmp(key, "refresh_webpage") == 0) {
            int sec = atoi(val);
            if (sec < 1) sec = 1;
            s_cfg.refresh_ms = sec * 1000;
        } else if (strcmp(key, "serial_log") == 0) {
            s_cfg.serial_log = atoi(val) != 0;
        } else if (strcmp(key, "web_log") == 0) {
            s_cfg.web_log = atoi(val) != 0;
        } else if (strcmp(key, "webshell") == 0) {
            s_cfg.webshell_enable = atoi(val) != 0;
        } else if (strcmp(key, "usb_msc") == 0) {
            s_cfg.usb_msc = atoi(val) != 0;
        } else if (strcmp(key, "cpu_mhz") == 0) {
            long m = atol(val);
            if (m >= 48 && m <= 600) s_cfg.cpu_mhz = (uint32_t)m;
        } else if (strcmp(key, "vreg_mv") == 0) {
            long v = atol(val);
            if (v >= 800 && v <= 1300) s_cfg.vreg_mv = (uint16_t)v;
        } else if (strcmp(key, "usb_hid") == 0) {
            s_cfg.usb_hid = atoi(val) != 0;
        } else if (strcmp(key, "hid_active") == 0) {
            int v = atoi(val);
            s_cfg.hid_active = (v >= 0 && v < CFG_HID_MAX_PROFILES) ? (int8_t)v : -1;
        } else if (strcmp(key, "hid_running") == 0) {
            s_cfg.hid_running = atoi(val) != 0;
        } else if (strcmp(key, "hid_count") == 0) {
            int v = atoi(val);
            s_cfg.hid_count = (v >= 0 && v <= CFG_HID_MAX_PROFILES) ? v : 0;
        } else if (strncmp(key, "hid_p", 5) == 0 && key[5] >= '0' && key[5] <= '9') {
            int p = atoi(key + 5);
            if (p < 0 || p >= CFG_HID_MAX_PROFILES) continue;
            const char *rest = strchr(key + 5, '_');
            if (!rest) continue;
            rest++; /* skip '_' */
            if (strcmp(rest, "count") == 0) {
                int v = atoi(val);
                s_cfg.hid_profiles[p].count = (v >= 0 && v <= CFG_HID_MAX_KEYS) ? (uint8_t)v : 0;
            } else if (strncmp(rest, "k", 1) == 0 && rest[1] >= '0' && rest[1] <= '9') {
                int k = atoi(rest + 1);
                if (k < 0 || k >= CFG_HID_MAX_KEYS) continue;
                const char *sub = strchr(rest + 1, '_');
                if (!sub) continue;
                sub++;
                if (strcmp(sub, "delay") == 0) {
                    long v = atol(val);
                    s_cfg.hid_profiles[p].delay_ms[k] = (v >= 0) ? (uint32_t)v : 0;
                } else if (strcmp(sub, "key") == 0) {
                    int v = atoi(val);
                    s_cfg.hid_profiles[p].key[k] = (v >= 0 && v <= 255) ? (uint8_t)v : 0;
                }
            }
        } else if (strcmp(key, "hid_periodic") == 0) {
            s_cfg.hid_periodic = atoi(val) != 0;
        } else if (strcmp(key, "hid_seq_rnd_pct") == 0) {
            int v = atoi(val);
            s_cfg.hid_seq_rnd_pct = (v >= 0 && v <= 30) ? (uint8_t)v : 10;
        } else if (strcmp(key, "hid_per_rnd_pct") == 0) {
            int v = atoi(val);
            s_cfg.hid_per_rnd_pct = (v >= 0 && v <= 10) ? (uint8_t)v : 1;
        } else if (strcmp(key, "hid_pressed_ms") == 0) {
            int v = atoi(val);
            s_cfg.hid_pressed_ms = (v >= 0 && v <= 5000) ? (uint16_t)v : 10;
        } else if (strcmp(key, "hid_periodic_active") == 0) {
            int v = atoi(val);
            s_cfg.hid_periodic_active = (v >= 0 && v < CFG_HID_MAX_PROFILES) ? (int8_t)v : -1;
        } else if (strcmp(key, "hid_periodic_count") == 0) {
            int v = atoi(val);
            s_cfg.hid_periodic_count = (v >= 0 && v <= CFG_HID_MAX_PROFILES) ? v : 0;
        } else if (strncmp(key, "hid_periodic_p", 14) == 0 && key[14] >= '0' && key[14] <= '9') {
            int p = atoi(key + 14);
            if (p < 0 || p >= CFG_HID_MAX_PROFILES) continue;
            const char *rest = strchr(key + 14, '_');
            if (!rest) continue;
            rest++;
            if (strcmp(rest, "count") == 0) {
                int v = atoi(val);
                s_cfg.hid_periodic_profiles[p].count = (v >= 0 && v <= CFG_HID_MAX_KEYS) ? (uint8_t)v : 0;
            } else if (strncmp(rest, "k", 1) == 0 && rest[1] >= '0' && rest[1] <= '9') {
                int k = atoi(rest + 1);
                if (k < 0 || k >= CFG_HID_MAX_KEYS) continue;
                const char *sub = strchr(rest + 1, '_');
                if (!sub) continue;
                sub++;
                if (strcmp(sub, "period") == 0) {
                    long v = atol(val);
                    s_cfg.hid_periodic_profiles[p].period_ms[k] = (v >= 0) ? (uint32_t)v : 0;
                } else if (strcmp(sub, "key") == 0) {
                    int v = atoi(val);
                    s_cfg.hid_periodic_profiles[p].key[k] = (v >= 0 && v <= 255) ? (uint8_t)v : 0;
                }
            }
        } else if (strncmp(key, "wifi[", 5) == 0 ||
                   (strncmp(key, "wifi", 4) == 0 &&
                    key[4] >= '0' && key[4] <= '9')) {
            int idx = key[4] == '[' ? atoi(key + 5) : atoi(key + 4);
            if (idx < 0 || idx >= CFG_WIFI_MAX) continue;
            if (idx >= s_cfg.wifi_count) s_cfg.wifi_count = idx + 1;
            config_wifi_parse_line(val, &s_cfg.wifi[idx]);
        } else if (strncmp(key, "pin", 3) == 0 &&
                   key[3] >= '0' && key[3] <= '9') {
            int pin = atoi(key + 3);
            if (!dash_pin_valid(pin)) continue;
            char *dot = strchr(key + 3, '.');
            if (!dot) continue;
            if (strcmp(dot, ".mode") == 0) {
                int mode = DASH_GPIO_MODE_INPUT;
                if (!strcmp(val, "output_lo")) mode = DASH_GPIO_MODE_OUT_LO;
                else if (!strcmp(val, "output_hi")) mode = DASH_GPIO_MODE_OUT_HI;
                else if (!strcmp(val, "pwm")) mode = DASH_GPIO_MODE_PWM;
                else if (!strcmp(val, "adc")) mode = DASH_GPIO_MODE_ADC;
                gpio_set_mode_state(pin, mode);
            } else if (strcmp(dot, ".duty") == 0) {
                s_gpio_pwm_duty[pin] = atoi(val);
                if (s_gpio_pwm_duty[pin] < 0) s_gpio_pwm_duty[pin] = 0;
                if (s_gpio_pwm_duty[pin] > 100) s_gpio_pwm_duty[pin] = 100;
            } else if (strcmp(dot, ".freq") == 0) {
                s_gpio_pwm_freq[pin] = atoi(val);
                if (s_gpio_pwm_freq[pin] < 1) s_gpio_pwm_freq[pin] = 1;
                if (s_gpio_pwm_freq[pin] > 40000) s_gpio_pwm_freq[pin] = 40000;
            } else if (strcmp(dot, ".log_enable") == 0) {
                s_gpio_log[pin].enabled = atoi(val) ? 1 : 0;
            } else if (strcmp(dot, ".log_mode") == 0) {
                s_gpio_log[pin].mode = atoi(val);
                if (s_gpio_log[pin].mode < 0 ||
                    s_gpio_log[pin].mode > GPIO_LOG_ADC_THRESH)
                    s_gpio_log[pin].mode = 0;
            } else if (strcmp(dot, ".log_trigger_sec") == 0) {
                s_gpio_log[pin].trigger_sec = atoi(val);
            } else if (strcmp(dot, ".log_trigger_level") == 0) {
                s_gpio_log[pin].trigger_level = atoi(val) ? 1 : 0;
            } else if (strcmp(dot, ".log_adc_threshold") == 0) {
                s_gpio_log[pin].adc_threshold = atoi(val);
                if (s_gpio_log[pin].adc_threshold < 0) s_gpio_log[pin].adc_threshold = 0;
                if (s_gpio_log[pin].adc_threshold > 100) s_gpio_log[pin].adc_threshold = 100;
            } else if (strcmp(dot, ".log_adc_greater") == 0) {
                s_gpio_log[pin].adc_greater = atoi(val) ? 1 : 0;
            } else if (strcmp(dot, ".log_trigger_pin") == 0) {
                s_gpio_log[pin].trigger_pin = atoi(val);
            } else if (strcmp(dot, ".log_max_entries") == 0) {
                s_gpio_log[pin].max_entries = atoi(val);
                if (s_gpio_log[pin].max_entries < 10) s_gpio_log[pin].max_entries = 10;
                if (s_gpio_log[pin].max_entries > 5000) s_gpio_log[pin].max_entries = 5000;
            } else if (strcmp(dot, ".log_freq_ms") == 0) {
                s_gpio_log[pin].freq_ms = atoi(val);
                if (s_gpio_log[pin].freq_ms < 10) s_gpio_log[pin].freq_ms = 10;
            }
        }
    }
    fclose(f);
}

static bool line_is_managed(const char *l)
{
    static const char *prefixes[] = {
        "oled", "contrast", "webview", "refresh", "bt", "ble_log",
        "ble_scan", "mfg_", "web_log", "serial", "webshell", "usb_msc",
        "esp_ser", "uart_pt", "uart_baud", "esp_at_baud", "esp_at_http", "cpu_mhz", "vreg_mv",
        "wifi", "pin", "usb_hid", "hid_",
    };
    for (size_t i = 0; i < sizeof(prefixes) / sizeof(prefixes[0]); i++) {
        size_t pl = strlen(prefixes[i]);
        if (strncmp(l, prefixes[i], pl) != 0) continue;
        char c = l[pl];
        if (c == '\0' || c == '=' || c == '.' || c == '[' || c == '_' || (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z')) return true;
    }
    return false;
}

static void add_line(char **lines, int *nlines, const char *fmt, ...)
{
    if (*nlines >= CFG_SAVE_MAX_LINES) return;
    char buf[256];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    char *dup = strdup(buf);
    if (!dup) return;
    lines[(*nlines)++] = dup;
}

void config_save_full(void)
{
    char *lines[CFG_SAVE_MAX_LINES];
    int nlines = 0;

    /* keep unknown/comment lines verbatim */
    FILE *f = fopen(MOUNT_POINT "/config.txt", "r");
    if (f) {
        char lb[256];
        while (fgets(lb, sizeof(lb), f) && nlines < CFG_SAVE_MAX_LINES) {
            lb[strcspn(lb, "\r\n")] = '\0';
            if (lb[0] == '\0' || line_is_managed(lb)) continue;
            lines[nlines++] = strdup(lb);
        }
        fclose(f);
    }

    add_line(lines, &nlines, "refresh_ms=%d", s_cfg.refresh_ms);
    add_line(lines, &nlines, "serial_log=%d", s_cfg.serial_log ? 1 : 0);
    add_line(lines, &nlines, "web_log=%d", s_cfg.web_log ? 1 : 0);
    add_line(lines, &nlines, "webshell=%d", s_cfg.webshell_enable ? 1 : 0);
    add_line(lines, &nlines, "usb_msc=%d", s_cfg.usb_msc ? 1 : 0);
    if (s_cfg.cpu_mhz) add_line(lines, &nlines, "cpu_mhz=%lu", (unsigned long)s_cfg.cpu_mhz);
    if (s_cfg.vreg_mv) add_line(lines, &nlines, "vreg_mv=%u", (unsigned int)s_cfg.vreg_mv);

    add_line(lines, &nlines, "usb_hid=%d", s_cfg.usb_hid ? 1 : 0);
    add_line(lines, &nlines, "hid_active=%d", (int)s_cfg.hid_active);
    add_line(lines, &nlines, "hid_running=%d", s_cfg.hid_running ? 1 : 0);
    add_line(lines, &nlines, "hid_count=%d", s_cfg.hid_count);
    add_line(lines, &nlines, "hid_seq_rnd_pct=%d", (int)s_cfg.hid_seq_rnd_pct);
    add_line(lines, &nlines, "hid_per_rnd_pct=%d", (int)s_cfg.hid_per_rnd_pct);
    add_line(lines, &nlines, "hid_pressed_ms=%d", (int)s_cfg.hid_pressed_ms);
    for (int p = 0; p < s_cfg.hid_count && p < CFG_HID_MAX_PROFILES; p++) {
        add_line(lines, &nlines, "hid_p%d_count=%d", p, s_cfg.hid_profiles[p].count);
        for (int k = 0; k < s_cfg.hid_profiles[p].count && k < CFG_HID_MAX_KEYS; k++) {
            add_line(lines, &nlines, "hid_p%d_k%d_delay=%d", p, k, s_cfg.hid_profiles[p].delay_ms[k]);
            add_line(lines, &nlines, "hid_p%d_k%d_key=%d", p, k, s_cfg.hid_profiles[p].key[k]);
        }
    }

    add_line(lines, &nlines, "hid_periodic=%d", s_cfg.hid_periodic ? 1 : 0);
    add_line(lines, &nlines, "hid_periodic_active=%d", (int)s_cfg.hid_periodic_active);
    add_line(lines, &nlines, "hid_periodic_count=%d", s_cfg.hid_periodic_count);
    for (int p = 0; p < s_cfg.hid_periodic_count && p < CFG_HID_MAX_PROFILES; p++) {
        add_line(lines, &nlines, "hid_periodic_p%d_count=%d", p, s_cfg.hid_periodic_profiles[p].count);
        for (int k = 0; k < s_cfg.hid_periodic_profiles[p].count && k < CFG_HID_MAX_KEYS; k++) {
            add_line(lines, &nlines, "hid_periodic_p%d_k%d_period=%lu", p, k, (unsigned long)s_cfg.hid_periodic_profiles[p].period_ms[k]);
            add_line(lines, &nlines, "hid_periodic_p%d_k%d_key=%d", p, k, s_cfg.hid_periodic_profiles[p].key[k]);
        }
    }

    for (int i = 0; i < s_cfg.wifi_count; i++) {
        char ip_str[16] = "";
        if (s_cfg.wifi[i].ip) {
            uint32_t ip = s_cfg.wifi[i].ip;
            snprintf(ip_str, sizeof(ip_str), "%u.%u.%u.%u",
                     ip & 0xff, (ip >> 8) & 0xff,
                     (ip >> 16) & 0xff, (ip >> 24) & 0xff);
        }
        add_line(lines, &nlines, "wifi%d=%s,%s,%s", i,
                 s_cfg.wifi[i].ssid, s_cfg.wifi[i].pass, ip_str);
    }

    /* pin modes */
    for (int i = 0; i < s_dash_pin_count; i++) {
        int pin = s_dash_pins[i].gpio;
        int mode = gpio_get_mode(pin);
        if (mode == DASH_GPIO_MODE_INPUT && !s_gpio_pwm_duty[pin] &&
            !s_gpio_pwm_freq[pin])
            continue;
        add_line(lines, &nlines, "pin%d.mode=%s", pin, gpio_mode_str(mode));
        if (mode == DASH_GPIO_MODE_PWM) {
            add_line(lines, &nlines, "pin%d.duty=%d", pin, s_gpio_pwm_duty[pin]);
            add_line(lines, &nlines, "pin%d.freq=%d", pin, s_gpio_pwm_freq[pin]);
        }
    }

    /* gpio log settings */
    for (int i = 0; i < s_dash_pin_count; i++) {
        int pin = s_dash_pins[i].gpio;
        const gpio_log_cfg_t *lg = &s_gpio_log[pin];
        if (!lg->enabled && lg->mode == GPIO_LOG_DISABLED &&
            lg->trigger_sec == 0 && lg->trigger_level == 0 &&
            lg->adc_threshold == 50 && lg->adc_greater == 1 &&
            lg->trigger_pin == -1 &&
            lg->max_entries == 100 && lg->freq_ms == 1000)
            continue;
        add_line(lines, &nlines, "pin%d.log_enable=%d", pin, lg->enabled);
        add_line(lines, &nlines, "pin%d.log_mode=%d", pin, lg->mode);
        if (lg->trigger_sec)
            add_line(lines, &nlines, "pin%d.log_trigger_sec=%d", pin, lg->trigger_sec);
        if (lg->trigger_level)
            add_line(lines, &nlines, "pin%d.log_trigger_level=%d", pin, lg->trigger_level);
        if (lg->adc_threshold != 50)
            add_line(lines, &nlines, "pin%d.log_adc_threshold=%d", pin, lg->adc_threshold);
        if (!lg->adc_greater)
            add_line(lines, &nlines, "pin%d.log_adc_greater=0", pin);
        if (lg->trigger_pin >= 0)
            add_line(lines, &nlines, "pin%d.log_trigger_pin=%d", pin, lg->trigger_pin);
        if (lg->max_entries != 100)
            add_line(lines, &nlines, "pin%d.log_max_entries=%d", pin, lg->max_entries);
        if (lg->freq_ms != 1000)
            add_line(lines, &nlines, "pin%d.log_freq_ms=%d", pin, lg->freq_ms);
    }

    f = fopen(MOUNT_POINT "/config.txt", "w");
    if (!f) {
        LOGE(TAG, "config.txt write failed");
        for (int i = 0; i < nlines; i++) free(lines[i]);
        return;
    }
    for (int i = 0; i < nlines; i++) {
        if (lines[i]) fprintf(f, "%s\n", lines[i]);
        free(lines[i]);
    }
    fclose(f);
    LOGI(TAG, "config saved to config.txt");
}

/* shell 'config <key>': read a raw value from config.txt */
const char *config_get_value(const char *key)
{
    static char out[128];
    out[0] = '\0';
    FILE *f = fopen(MOUNT_POINT "/config.txt", "r");
    if (!f) return "(no config)";
    size_t klen = strlen(key);
    char line[256];
    while (fgets(line, sizeof(line), f)) {
        line[strcspn(line, "\r\n")] = '\0';
        if (strncmp(line, key, klen) == 0 && line[klen] == '=') {
            snprintf(out, sizeof(out), "%s", line + klen + 1);
            break;
        }
    }
    fclose(f);
    return out[0] ? out : "(not set)";
}
