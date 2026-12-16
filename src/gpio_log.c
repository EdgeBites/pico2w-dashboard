/* gpio_log.c - per-pin CSV data logger.
 * Ported from c3dash gpio_log_task(): one poll function driven from the
 * Arduino main loop (100ms cadence) instead of a FreeRTOS task.
 *
 * Modes: 0=disabled 1=timed(after N s from boot) 2=gpio_level 3=adc_threshold
 * Files: /data/log_gpio<P>_<SEQ>.csv
 */
#include <stdio.h>
#include <string.h>
#include <stdlib.h>

#include "dash_api.h"

static const char *TAG = "gpio_log";

#define MOUNT_POINT "/data"
#define POLL_MS 100

static bool s_poll_started = false;

static bool pin_has_adc(int pin)
{
    return dash_pin_valid(pin) && s_dash_pins[dash_pin_index(pin)].adc;
}

void gpio_log_defaults(void)
{
    for (int pin = 0; pin < MAX_PIN_LOG; pin++) {
        s_gpio_log[pin] = (gpio_log_cfg_t){
            .mode = GPIO_LOG_DISABLED,
            .trigger_sec = 0,
            .trigger_level = 0,
            .adc_threshold = 50,
            .adc_greater = 1,
            .trigger_pin = -1,
            .max_entries = 100,
            .freq_ms = 1000,
            .enabled = 0,
        };
        s_gpio_log_state[pin] = (gpio_log_state_t){0};
    }
}

void gpio_log_ensure_task(void)
{
    bool any = false;
    for (int i = 0; i < MAX_PIN_LOG; i++) {
        if (s_gpio_log[i].enabled && s_gpio_log[i].mode != GPIO_LOG_DISABLED) {
            any = true;
            break;
        }
    }
    s_poll_started = any;
}

/* called when /gpio_log enables a pin at runtime */
void gpio_log_start(void) { s_poll_started = true; }

static void seq_scan_cb(const char *name, size_t size, void *ud)
{
    (void)size;
    typedef struct { int pin; int max_seq; } seq_ctx_t;
    seq_ctx_t *c = (seq_ctx_t *)ud;
    int fpin = 0, n = 0;
    if (sscanf(name, "log_gpio%d_%d.csv", &fpin, &n) == 2 &&
        fpin == c->pin && n > c->max_seq)
        c->max_seq = n;
}

static int gpio_log_find_next_seq(int pin)
{
    typedef struct { int pin; int max_seq; } seq_ctx_t;
    seq_ctx_t ctx;
    ctx.pin = pin;
    ctx.max_seq = 0;
    br_fs_list(MOUNT_POINT, seq_scan_cb, &ctx);
    return ctx.max_seq + 1;
}

static int gpio_log_count_entries(const char *path)
{
    FILE *f = fopen(path, "r");
    if (!f) return 0;
    int count = 0;
    char line[256];
    if (fgets(line, sizeof(line), f)) {
        while (fgets(line, sizeof(line), f))
            count++;
    }
    fclose(f);
    return count;
}

void gpio_log_poll(uint32_t now_ms)
{
    static uint32_t last_poll = 0;
    if (!s_poll_started) return;
    if ((uint32_t)(now_ms - last_poll) < POLL_MS) return;
    last_poll = now_ms;

    for (int i = 0; i < s_dash_pin_count; i++) {
        int pin = s_dash_pins[i].gpio;
        gpio_log_cfg_t *lg = &s_gpio_log[pin];
        if (!lg->enabled || lg->mode == GPIO_LOG_DISABLED) continue;

        gpio_log_state_t *st = &s_gpio_log_state[pin];

        /* initialize file_seq on first run after boot */
        if (st->file_seq == 0) {
            st->file_seq = gpio_log_find_next_seq(pin);
            char cur_path[64];
            snprintf(cur_path, sizeof(cur_path),
                     MOUNT_POINT "/log_gpio%d_%d.csv", pin, st->file_seq);
            st->entry_count = gpio_log_count_entries(cur_path);
            if (st->entry_count > 0 && st->entry_count < lg->max_entries)
                st->logging = 1;
        }

        /* per-pin sampling frequency */
        if ((uint32_t)(now_ms - st->last_log_ms) < (uint32_t)lg->freq_ms)
            continue;

        int value = 0;
        bool triggered = false;
        bool is_timed_mode = (lg->mode == GPIO_LOG_TIMED);

        if (is_timed_mode) {
            value = br_gpio_read(pin);
            if (uptime_s() >= (uint32_t)lg->trigger_sec) {
                triggered = true;
                st->logging = 1;
            }
        } else if (lg->mode == GPIO_LOG_GPIO_LEVEL) {
            int trig_pin = lg->trigger_pin >= 0 ? lg->trigger_pin : pin;
            value = br_gpio_read(trig_pin);
            if (value == lg->trigger_level) {
                if (!st->logging) {
                    triggered = true;
                    st->logging = 1;
                    st->entry_count = 0;
                    st->file_seq = gpio_log_find_next_seq(pin);
                } else {
                    triggered = (st->entry_count < lg->max_entries);
                }
            } else {
                st->logging = 0;   /* allow re-trigger on next transition */
            }
        } else if (lg->mode == GPIO_LOG_ADC_THRESH) {
            int trig_pin = lg->trigger_pin >= 0 ? lg->trigger_pin : pin;
            if (pin_has_adc(trig_pin)) {
                int raw = gpio_adc_raw(trig_pin);
                if (raw >= 0) {
                    value = raw * 100 / 4095;
                    bool above = value > lg->adc_threshold;
                    bool cond_ok = lg->adc_greater ? above : !above;
                    if (cond_ok) {
                        if (!st->logging) {
                            triggered = true;
                            st->logging = 1;
                            st->entry_count = 0;
                            st->file_seq = gpio_log_find_next_seq(pin);
                        } else {
                            triggered = (st->entry_count < lg->max_entries);
                        }
                    } else {
                        st->logging = 0;
                    }
                }
            }
        }

        if (!triggered) continue;
        if (!fs_ready() || br_usb_drive_active()) continue;  /* no volume */

        char path[64];
        snprintf(path, sizeof(path),
                 MOUNT_POINT "/log_gpio%d_%d.csv", pin, st->file_seq);

        FILE *f = fopen(path, "a");
        if (!f) continue;

        fseek(f, 0, SEEK_END);
        bool file_empty = ftell(f) == 0;
        if (file_empty)
            fprintf(f, "uptime_ms,value,trigger_mode,trigger_cond\n");

        const char *cond_str = "";
        if (lg->mode == GPIO_LOG_TIMED) cond_str = "after boot";
        else if (lg->mode == GPIO_LOG_GPIO_LEVEL)
            cond_str = lg->trigger_level ? "HI" : "LO";
        else if (lg->mode == GPIO_LOG_ADC_THRESH)
            cond_str = lg->adc_greater ? ">" : "<";

        fprintf(f, "%lu,%d,%d,\"%s\"\n",
                (unsigned long)now_ms, value, lg->mode, cond_str);
        fclose(f);

        st->last_log_ms = now_ms;
        st->entry_count++;

        if (st->entry_count >= lg->max_entries) {
            if (is_timed_mode) {
                st->file_seq = gpio_log_find_next_seq(pin);
                st->entry_count = 0;
            } else {
                st->logging = 0;
                LOGI(TAG, "pin%d file %d full, stopped", pin, st->file_seq);
            }
        }
    }
}
