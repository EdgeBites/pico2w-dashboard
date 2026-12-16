/* dash_api.h - shared types and bridge API for dash2 (Pico 2W port of c3dash)
 *
 * Application logic is plain C. Platform-specific work (WiFi, LittleFS,
 * GPIO/PWM/ADC, serial, reboot) is reached through the br_* bridge functions
 * implemented in main.cpp.
 */
#pragma once

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include <sys/types.h>
#ifndef _SSIZE_T_DEFINED
#include <unistd.h>
#endif

#ifdef __cplusplus
extern "C" {
#endif

/* ------------------------------------------------------------------ */
/* USB HID keyboard emulation profiles                                 */
/* ------------------------------------------------------------------ */

#define CFG_HID_MAX_PROFILES 16
#define CFG_HID_MAX_KEYS     12

typedef struct {
    uint32_t delay_ms[CFG_HID_MAX_KEYS];   /* delay before each keypress in ms */
    uint8_t key[CFG_HID_MAX_KEYS];        /* HID keycode (0 = unused slot) */
    uint8_t count;                         /* active keys in this profile (0-12) */
} hid_profile_t;

typedef struct {
    uint32_t period_ms[CFG_HID_MAX_KEYS];  /* repeat interval per key in ms */
    uint8_t key[CFG_HID_MAX_KEYS];         /* HID keycode (0 = unused slot) */
    uint8_t count;                          /* active keys in this profile (0-12) */
} hid_periodic_profile_t;

/* ------------------------------------------------------------------ */
/* Config (trimmed from c3dash: no OLED, no BLE, no OTA)               */
/* ------------------------------------------------------------------ */

#define CFG_WIFI_MAX 4

typedef struct {
    char ssid[33];
    char pass[65];
    uint32_t ip;   /* host-order; 0 = DHCP */
    uint32_t gw;
    uint32_t nm;
} wifi_net_t;

typedef struct {
    int refresh_ms;         /* webpage poll interval (min 200) */
    bool serial_log;        /* Log tab visible in web UI */
    bool web_log;           /* capture logs for web Log tab */
    bool webshell_enable;   /* POST /shell endpoint */
    bool usb_msc;           /* expose volume as native USB drive */
    uint32_t cpu_mhz;       /* CPU frequency MHz (0=default 200) */
    uint16_t vreg_mv;       /* VREG voltage mV (0=default 1150) */
    wifi_net_t wifi[CFG_WIFI_MAX];
    int wifi_count;
    bool usb_hid;                         /* USB HID Emulation enable */
    int8_t hid_active;                    /* selected profile index (-1 = none) */
    bool hid_running;                     /* sequential playback ON/OFF */
    int hid_count;                        /* number of profiles (0-16) */
    hid_profile_t hid_profiles[CFG_HID_MAX_PROFILES];
    bool hid_periodic;                    /* periodic profiles enable */
    int8_t hid_periodic_active;           /* active periodic profile index (-1=none) */
    int hid_periodic_count;               /* number of periodic profiles (0-16) */
    hid_periodic_profile_t hid_periodic_profiles[CFG_HID_MAX_PROFILES];
    uint8_t hid_seq_rnd_pct;              /* 0-30, random delay % for sequential profiles */
    uint8_t hid_per_rnd_pct;              /* 0-10, random delay % for periodic profiles */
    uint16_t hid_pressed_ms;              /* key hold time before release (0-5000, default 10) */
} dev_config_t;

extern dev_config_t s_cfg;

/* ------------------------------------------------------------------ */
/* GPIO modes                                                          */
/* ------------------------------------------------------------------ */

#define DASH_GPIO_MODE_INPUT    0
#define DASH_GPIO_MODE_OUT_LO   1
#define DASH_GPIO_MODE_OUT_HI   2
#define DASH_GPIO_MODE_PWM      3
#define DASH_GPIO_MODE_ADC      4

/* Pin table exposed by the dashboard (Pico W usable pins) */
typedef struct {
    int gpio;
    bool adc;       /* GP26/27/28 */
} dash_pin_t;
extern const dash_pin_t s_dash_pins[];
extern const int s_dash_pin_count;
bool dash_pin_valid(int gpio);
int dash_pin_index(int gpio);   /* -1 if not exposed */

/* gpio_ctl.c */
void gpio_init_all(void);
void gpio_apply_mode(int pin, int mode, int duty, int freq);
const char *gpio_mode_str(int mode);
int gpio_read_level(int pin);
bool gpio_is_output(int pin);
int gpio_adc_raw(int pin);      /* -1 if not ADC-capable */
int gpio_get_mode(int pin);     /* configured DASH_GPIO_MODE_* */
void gpio_set_mode_state(int pin, int mode);  /* update tracked state only */

/* Per-pin configured state (for /api JSON) */
extern int s_gpio_pwm_duty[30];
extern int s_gpio_pwm_freq[30];

/* ------------------------------------------------------------------ */
/* GPIO CSV logging (gpio_log.c)                                       */
/* ------------------------------------------------------------------ */

#define GPIO_LOG_DISABLED   0
#define GPIO_LOG_TIMED      1
#define GPIO_LOG_GPIO_LEVEL 2
#define GPIO_LOG_ADC_THRESH 3

typedef struct {
    int mode;
    int trigger_sec;
    int trigger_level;
    int adc_threshold;
    int adc_greater;
    int trigger_pin;
    int max_entries;
    int freq_ms;
    int enabled;
} gpio_log_cfg_t;

typedef struct {
    int file_seq;
    int entry_count;
    uint32_t last_log_ms;
    int last_trigger_val;
    int logging;
} gpio_log_state_t;

#define MAX_PIN_LOG 30
extern gpio_log_cfg_t s_gpio_log[MAX_PIN_LOG];
extern gpio_log_state_t s_gpio_log_state[MAX_PIN_LOG];

void gpio_log_defaults(void);
void gpio_log_ensure_task(void);     /* starts polling if any pin enabled */
void gpio_log_start(void);           /* re-arm after runtime enable */
void gpio_log_poll(uint32_t now_ms); /* called from main loop */

/* ------------------------------------------------------------------ */
/* Logging ring buffer + macros                                        */
/* ------------------------------------------------------------------ */

void log_ring_init(void);
void log_ring_set(bool enable);
int log_ring_count(void);
uint32_t log_ring_last_seq(void);
/* copies line with seq == want into out; returns length or 0 if gone */
size_t log_ring_get(uint32_t want_seq, char *out, size_t out_size);

void dash_vlog(char level, const char *tag, const char *fmt, ...)
        __attribute__((format(printf, 3, 4)));

#define LOGE(tag, ...) dash_vlog('E', tag, __VA_ARGS__)
#define LOGW(tag, ...) dash_vlog('W', tag, __VA_ARGS__)
#define LOGI(tag, ...) dash_vlog('I', tag, __VA_ARGS__)
#define LOGD(tag, ...) dash_vlog('D', tag, __VA_ARGS__)

/* ------------------------------------------------------------------ */
/* WiFi bridges (main.cpp)                                             */
/* ------------------------------------------------------------------ */

void br_wifi_begin_async(const char *ssid, const char *pass);
bool br_wifi_connected(void);
uint8_t br_wifi_status_cached(void);
uint8_t br_wifi_status_refresh(void);
void br_wifi_status_invalidate(void);
int8_t br_wifi_rssi(void);
const char *br_wifi_mac(void);          /* "AA:BB:CC:DD:EE:FF" static buf */
uint32_t br_wifi_local_ip(void);        /* host order, 0 if none */
void br_wifi_apply_static(uint32_t ip, uint32_t gw, uint32_t nm);

/* ------------------------------------------------------------------ */
/* FS bridges                                                          */
/* ------------------------------------------------------------------ */

bool br_fs_mount(void);
bool br_fs_format(void);        /* caller must arm watchdog first */
uint64_t br_fs_total_bytes(void);
uint64_t br_fs_used_bytes(void);
typedef void (*fs_list_cb)(const char *name, size_t size, void *ud);
bool br_fs_list(const char *path, fs_list_cb cb, void *ud);

/* USB drive: true while the host has the mass-storage volume mounted;
 * device-side /data access must be gated while active. */
bool br_usb_drive_active(void);
/* periodic maintenance (commit staged host writes, cache purge after
 * host disconnect) each loop */
void br_fs_service(void);
void br_usb_drive_begin(void);

/* USB HID keyboard */
void br_hid_begin(void);
bool br_hid_ready(void);
void br_hid_send(uint8_t keycode);
void br_hid_release(void);
void hid_tick(uint32_t now_ms);

/* Watchdog (global, fed from both cores), scratch, misc */
void br_wdt_enable(uint32_t ms);
void br_wdt_feed(void);
uint32_t br_scratch0_get(void);
void br_scratch0_set(uint32_t v);
uint32_t br_scratch1_get(void);
void br_scratch1_set(uint32_t v);
void br_cs_init(void);
void br_lock(void);
void br_unlock(void);
void br_delay_ms(uint32_t ms);   /* Arduino delay(): pumps TinyUSB */
bool br_rts_open_edge(void);     /* RTS rising edge w/ 50ms debounce */

/* ------------------------------------------------------------------ */
/* GPIO / PWM / ADC bridges                                            */
/* ------------------------------------------------------------------ */

void br_gpio_output(int pin, int level);
void br_gpio_input(int pin, bool pullup);
int br_gpio_read(int pin);
bool br_pwm_start(int pin, int freq_hz, int duty_pct); /* duty 0-100 */
void br_pwm_stop(int pin);
int br_adc_read(int pin);   /* raw 12-bit, -1 on error */

/* ------------------------------------------------------------------ */
/* Misc system bridges                                                 */
/* ------------------------------------------------------------------ */

uint32_t br_millis(void);
uint32_t br_micros(void);
float br_temp_celsius(void);
uint32_t br_free_heap(void);
uint32_t br_total_heap(void);
uint32_t br_min_free_heap(void);        /* software-tracked low water mark */
void br_min_heap_update(void);          /* sample current free into min */
void br_serial_write(const char *s, size_t len);
void br_serial_service(void);   /* drain log ring to USB CDC + UART (core0) */
size_t br_serial_raw_write(const char *s, size_t len); /* raw CDC write (main.cpp) */
void br_serial_webshell_poll(void); /* handle USB CDC input as webshell */
void br_reboot(void);
bool br_reboot_is_pending(void);
uint32_t br_cpu_hz(void);               /* live clk_sys */
uint32_t br_peri_hz(void);              /* live clk_peri */
uint32_t br_flash_freq_hz(void);        /* live XIP SPI clk */
uint16_t br_vreg_mv(void);              /* core VREG mV */
bool br_cpu_set_mhz(uint32_t mhz);      /* set CPU freq MHz (48-600), returns true on success */
bool br_vreg_set_mv(uint16_t mv);       /* set VREG voltage mV (800-1300), returns true on success */
uint16_t br_flash_mb(void);             /* total flash in MB */
uint64_t br_flash_unique_id64(void);
const char *br_core_version(void);      /* arduino-pico version string */

/* ------------------------------------------------------------------ */
/* Mini HTTP server (httpd.c)                                          */
/* ------------------------------------------------------------------ */

enum {
    HTTP_GET = 1,
    HTTP_POST,
    HTTP_PUT,
    HTTP_DELETE,
};

typedef struct http_req http_req_t;

struct http_io {
    /* recv: >0 = bytes read; 0 = timeout/no data; -1 = error/closed; -2 = would block */
    int (*recv)(char *buf, size_t maxlen, void *ud);
    /* send: returns bytes actually sent/buffered; 0 = would block */
    size_t (*send)(const char *buf, size_t len, void *ud);
    void (*stop)(void *ud);
};

/* Serve exactly one HTTP request using io/ud, then return.
 * Non-blocking: returns immediately on would-block (retry next pass).
 * recv() should apply its own idle timeouts. */
void http_serve_one(const struct http_io *io, void *ud);

/* Reset header-read state (call on connection close). */
void http_reset(void);

/* True while a multi-segment body send is in progress (s_send.active). */
bool http_send_active(void);

/* Handler signature: send response via helpers, then return. */
typedef void (*http_handler_fn)(http_req_t *req);

struct http_req {
    int method;
    char uri[96];
    char query[1024];
    long content_len;       /* from header, may be 0 */
    long body_remaining;

    /* body bytes already read together with the headers */
    const char *pre;
    int pre_len;

    /* response state */
    bool hdr_sent;
    bool chunked;
    bool keep_alive;
    const char *status;     /* e.g. "400 Bad Request" */
    char ctype[48];
    char extra_hdr[80];     /* optional raw header line "X-Y: z\r\n" */

    const struct http_io *io;
    void *ud;
};

/* Response helpers mirroring esp_http_server semantics */
void resp_set_type(http_req_t *req, const char *ctype);
void resp_set_status(http_req_t *req, const char *status);
int resp_send(http_req_t *req, const char *data, ssize_t len); /* -1=strlen */
int resp_send_chunk(http_req_t *req, const char *data, ssize_t len);
int resp_redirect(http_req_t *req, const char *loc);

/* Query parsing like httpd_query_key_value: returns 0 on found */
int query_key(const http_req_t *req, const char *key, char *val, size_t val_size);

/* Stream next body bytes; returns >0 read, 0 when body complete, <0 error */
int body_recv(http_req_t *req, char *buf, size_t maxlen);

/* handlers.c: dispatch one request to the route table */
void routes_dispatch(http_req_t *req);

/* storage lifecycle (dash_main.c)
 * FS_OK      volume mounted, /data usable
 * FS_FAIL    mount failed this boot (breaker counts consecutive fails)
 * FS_BROKEN  breaker open: storage disabled until POST /storage_reset_fs
 */
enum { FS_UNSET = 0, FS_OK = 1, FS_FAIL = 2, FS_BROKEN = 3 };
int fs_state(void);
bool fs_ready(void);             /* fs_state() == FS_OK */
void storage_bootstrap(void);    /* deferred mount + MSC + config load */
bool storage_reset_fs(void);     /* watchdog-guarded reformat + remount */

/* HTTP accept/serve plumbing (main.cpp) */
const struct http_io *br_http_io(void);
bool br_http_poll(void);     /* true while a client is connected */
void br_http_listen(void);

/* dash_main.c */
void app_main(void);
void app_poll(void);
void wifi_tick(uint32_t now_ms);

/* config.c */
void config_load(void);
void config_save_full(void);
const char *config_get_value(const char *key);   /* for shell 'config' cmd */
void config_wifi_parse_line(char *val, wifi_net_t *e); /* "ssid,pass,ip" */
uint32_t dash_parse_ip(const char *s);

/* api_json.c */
void api_send_json(http_req_t *req);

/* coremark_task.c */
bool coremark_start(uint32_t iter);
void coremark_poll(uint32_t now_ms);
bool coremark_is_running(void);
bool coremark_is_done(void);
float coremark_score(void);
int coremark_pr(void);
float coremark_mhz(void);
uint32_t coremark_iter(void);
const char *coremark_out(void);

/* webshell_port.c: runs command, appends output to out buffer */
void webshell_run(const char *cmdline, char *out, size_t out_size);
#define SHELL_BUF_SIZE 2048
void freertos_cli_init(void);

/* storage (handlers.c) */

/* uptime seconds */
uint32_t uptime_s(void);

/* system stats shared with /api (dash_main.c) */
extern volatile float s_temp_celsius;
extern volatile float s_temp_min;
extern volatile float s_temp_max;
extern volatile int s_cpu_load[2];
extern volatile uint32_t g_http_wait_ms;  /* recv idle ms, main.cpp */
int wifi_active_slot(void);

#ifdef __cplusplus
}
#endif
