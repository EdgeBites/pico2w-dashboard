/* api_json.c - GET /api JSON builder.
 * Ported from c3dash api_handler() with the BLE and OLED fields removed.
 * Same chunked streaming approach: fixed buffer, incremental chunks.
 */
#include <stdio.h>
#include <string.h>

#include "dash_api.h"
#include "build_info.h"

#define SEND_CHUNK(req, buf)                                       \
    do {                                                           \
        if (resp_send_chunk(req, buf, -1) != 0) return;            \
    } while (0)

void api_send_json(http_req_t *req)
{
    static char buf[2048];
    int n;

    int rssi = br_wifi_rssi();
    uint32_t ip = br_wifi_local_ip();
    const char *ssid = wifi_active_slot() < s_cfg.wifi_count
                           ? s_cfg.wifi[wifi_active_slot()].ssid
                           : "";

    uint64_t fs_total = br_fs_total_bytes();
    uint64_t fs_used = br_fs_used_bytes();

    uint32_t flash_hz = br_flash_freq_hz();
    uint16_t vreg = br_vreg_mv();
    resp_set_type(req, "application/json");
    resp_set_status(req, "200 OK");

    n = snprintf(buf, sizeof(buf),
                 "{\"wifi\":\"%s\",\"rssi\":%d,\"ip\":\"%u.%u.%u.%u\","
                  "\"chip\":\"rp2350\",\"cores\":2,"
                  "\"flash_mb\":%u,\"flash_hz\":%lu,\"vreg_mv\":%u,"
                  "\"fs_total\":%lu,\"fs_free\":%lu,\"fs_used\":%lu,"
                  "\"mac\":\"%s\",\"idf\":\"arduino-pico %s\","
                  "\"heap_total\":%lu,\"heap_free\":%lu,\"heap_min\":%lu,"
                  "\"heap_largest\":%lu,"
                   "\"cpu_mhz\":%d,\"peri_mhz\":%d,\"load0\":%d,\"load1\":%d,"
                  "\"temp\":%.1f,\"temp_min\":%.1f,\"temp_max\":%.1f,"
                  "\"uptime\":%lu,"
                   "\"fs_ok\":%d,\"usb_msc\":%d,"
                   "\"refresh\":%d,"
                    "\"coremark\":%.1f,\"pr\":%d,\"coremark_mhz\":%.2f,\"cm_iter\":%lu,\"cm_busy\":%d,"
                  "\"build\":%d,\"build_ts\":\"%s\",\"build_git\":\"-\","
                  "\"pins\":[",
                 ssid, rssi,
                 ip & 0xff, (ip >> 8) & 0xff, (ip >> 16) & 0xff,
                 (ip >> 24) & 0xff,
                 br_flash_mb(), (unsigned long)flash_hz, (unsigned int)vreg,
                 (unsigned long)fs_total, (unsigned long)(fs_total - fs_used),
                 (unsigned long)fs_used,
                 br_wifi_mac(), br_core_version(),
                 (unsigned long)br_total_heap(), (unsigned long)br_free_heap(),
                 (unsigned long)br_min_free_heap(),
                 (unsigned long)br_free_heap(),
                   (int)(br_cpu_hz() / 1000000), (int)(br_peri_hz() / 1000000), s_cpu_load[0], s_cpu_load[1],
                 (double)s_temp_celsius,
                 s_temp_min > 900 ? 0.0 : (double)s_temp_min,
                 s_temp_max < -100 ? 0.0 : (double)s_temp_max,
                 (unsigned long)uptime_s(),
                   fs_state(), s_cfg.usb_msc ? 1 : 0,
                    s_cfg.refresh_ms,
                    (double)coremark_score(), coremark_pr(), (double)coremark_mhz(), (unsigned long)coremark_iter(), coremark_is_running()?1:0,
                  BUILD_NUMBER, BUILD_TS);
    if (n > 0) SEND_CHUNK(req, buf);

    for (int i = 0; i < s_dash_pin_count; i++) {
        int gpio = s_dash_pins[i].gpio;
        int lvl = gpio_is_output(gpio)
                      ? (gpio_get_mode(gpio) == DASH_GPIO_MODE_OUT_HI ? 1 : 0)
                      : br_gpio_read(gpio);
        const char *sep = (i + 1 < s_dash_pin_count) ? "," : "";
        int raw = s_dash_pins[i].adc ? gpio_adc_raw(gpio) : -1;
        int mv = raw >= 0 ? raw * 3300 / 4095 : -1;

        const gpio_log_cfg_t *lg = &s_gpio_log[gpio];
        if (raw >= 0) {
            n = snprintf(buf, sizeof(buf),
                         "{\"g\":%d,\"l\":%d,\"a\":%d,\"v\":%d,\"o\":%d,"
                         "\"mode\":\"%s\",\"duty\":%d,\"freq\":%d,"
                         "\"le\":%d,\"lm\":%d,\"ls\":%d,\"ll\":%d,"
                         "\"lat\":%d,\"lag\":%d,\"lp\":%d,\"lx\":%d,\"lf\":%d}%s",
                         gpio, lvl, raw, mv,
                         gpio_is_output(gpio) ? 1 : 0,
                         gpio_mode_str(gpio_get_mode(gpio)),
                         s_gpio_pwm_duty[gpio], s_gpio_pwm_freq[gpio],
                         lg->enabled, lg->mode, lg->trigger_sec,
                         lg->trigger_level, lg->adc_threshold, lg->adc_greater,
                         lg->trigger_pin, lg->max_entries, lg->freq_ms, sep);
        } else {
            n = snprintf(buf, sizeof(buf),
                         "{\"g\":%d,\"l\":%d,\"o\":%d,"
                         "\"mode\":\"%s\",\"duty\":%d,\"freq\":%d,"
                         "\"le\":%d,\"lm\":%d,\"ls\":%d,\"ll\":%d,"
                         "\"lat\":%d,\"lag\":%d,\"lp\":%d,\"lx\":%d,\"lf\":%d}%s",
                         gpio, lvl, gpio_is_output(gpio) ? 1 : 0,
                         gpio_mode_str(gpio_get_mode(gpio)),
                         s_gpio_pwm_duty[gpio], s_gpio_pwm_freq[gpio],
                         lg->enabled, lg->mode, lg->trigger_sec,
                         lg->trigger_level, lg->adc_threshold, lg->adc_greater,
                         lg->trigger_pin, lg->max_entries, lg->freq_ms, sep);
        }
        if (n > 0) SEND_CHUNK(req, buf);
    }

    snprintf(buf, sizeof(buf), "]}");
    SEND_CHUNK(req, buf);
    resp_send_chunk(req, NULL, 0);
}
