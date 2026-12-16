/* dash_main.c - boot sequencing, main-loop scheduling, WiFi failover,
 * storage lifecycle (deferred mount + watchdog/breaker protection).
 * Ported from c3dash.c app_main()/wifi_* with the OLED/BLE parts removed.
 */
#include <stdio.h>
#include <string.h>

#include "dash_api.h"

static const char *TAG = "dash2";
static const char *BTAG = "boot";

#define RTS_REBOOT_MAGIC 0x52545331   /* "RTS1" – survives watchdog reset */

/* ------------------------------------------------------------------ */
/* System state shared with /api                                       */
/* ------------------------------------------------------------------ */

volatile float s_temp_celsius = 0.0f;
volatile float s_temp_min = 1000.0f;
volatile float s_temp_max = -1000.0f;
volatile int s_cpu_load[2] = {0, 0};  /* per-core load 0-100% */

uint32_t uptime_s(void) { return br_millis() / 1000u; }

/* ------------------------------------------------------------------ */
/* Storage lifecycle                                                   */
/* ------------------------------------------------------------------ */

static int s_fs_state = FS_UNSET;

int fs_state(void) { return s_fs_state; }
bool fs_ready(void) { return s_fs_state == FS_OK; }

#define MAX_MOUNT_FAILURES 2

/* Called once from the first app_poll() pass - AFTER the host has had a
 * chance to enumerate CDC, so even a wedged flash operation leaves the
 * serial console reachable. */
void storage_bootstrap(void)
{
    uint32_t fails = br_scratch0_get();
    if (fails > 9) {
        br_scratch0_set(0);   /* garbage guard */
        fails = 0;
    }
    /* Host owns the MSC drive (Linux auto-mounts it): a mount attempt
     * here would block until the watchdog resets us — infinite boot
     * loop. Skip FS entirely this boot and run on defaults.
     * Storage recovers next clean boot. */
    if (br_usb_drive_active()) {
        LOGW(BTAG, "host owns MSC drive - skipping fs mount (defaults)");
        s_fs_state = FS_FAIL;
        return;
    }
    if (fails >= MAX_MOUNT_FAILURES) {
        s_fs_state = FS_BROKEN;
        LOGE(BTAG, "fs broken after %u failed mounts - storage disabled",
             (unsigned)fails);
        LOGE(BTAG, "recover with: curl -X POST http://<ip>/storage_reset_fs");
        return;
    }

    LOGI(BTAG, "mounting /data (attempt %u)...", (unsigned)(fails + 1));
    /* Pre-count this attempt BEFORE mounting: a wedged mount ends in a
     * watchdog reset (the counter is the only thing that survives), so
     * post-failure counting would never advance and the boot loop would
     * run forever on a dirty volume. Cleared on success. */
    br_scratch0_set(fails + 1);
    bool ok = br_fs_mount();   /* global 15s WDT covers any wedge */

    if (!ok) {
        s_fs_state = FS_FAIL;
        LOGE(BTAG, "fs mount FAILED (%u consecutive)", (unsigned)(fails + 1));
        /* volume may be garbage: the drive still gets attached below so
         * the host can format it natively */
    } else {
        br_scratch0_set(0);
        s_fs_state = FS_OK;
        LOGI(BTAG, "fs ok: %lu KB total",
             (unsigned long)(br_fs_total_bytes() / 1024));

        config_load();
        gpio_init_all();
        for (int i = 0; i < s_dash_pin_count; i++) {
            int pin = s_dash_pins[i].gpio;
            int mode = gpio_get_mode(pin);
            if (mode != DASH_GPIO_MODE_INPUT) {
                gpio_apply_mode(pin, mode, s_gpio_pwm_duty[pin],
                                s_gpio_pwm_freq[pin]);
            }
        }
        gpio_log_ensure_task();
        if (s_cfg.cpu_mhz) br_cpu_set_mhz(s_cfg.cpu_mhz);
        if (s_cfg.vreg_mv) br_vreg_set_mv(s_cfg.vreg_mv);
        LOGI(BTAG, "config loaded: wifi_count=%d refresh=%dms cpu_mhz=%lu vreg_mv=%u",
             s_cfg.wifi_count, s_cfg.refresh_ms,
             (unsigned long)s_cfg.cpu_mhz, (unsigned int)s_cfg.vreg_mv);
    }

    /* drive attaches unconditionally - even a broken volume shows up
     * at the host as an unformatted disk for native recovery */
    if (s_cfg.usb_msc) {
        br_usb_drive_begin();
    } else {
        LOGI(BTAG, "usb drive disabled by config (usb_msc=0)");
    }
    if (s_cfg.usb_hid) {
        br_hid_begin();
        LOGI(BTAG, "usb hid keyboard enabled");
    }
}

bool storage_reset_fs(void)
{
    if (br_usb_drive_active()) return false;

    LOGW(TAG, "reformatting filesystem...");
    bool ok = br_fs_format();   /* global WDT covers any wedge */

    if (!ok) {
        br_scratch0_set(MAX_MOUNT_FAILURES);
        s_fs_state = FS_BROKEN;
        LOGE(TAG, "reformat failed - storage disabled");
        return false;
    }

    br_scratch0_set(0);
    s_fs_state = FS_OK;
    config_load();            /* empty volume -> built-in defaults */
    gpio_init_all();
    gpio_log_ensure_task();
    if (s_cfg.usb_msc) br_usb_drive_begin();
    LOGI(TAG, "filesystem reformatted");
    return true;
}

/* ------------------------------------------------------------------ */
/* Temperature sampling                                                */
/* ------------------------------------------------------------------ */

static void temp_tick(uint32_t now)
{
    static uint32_t last = 0;
    if (now - last < 2000 && last != 0) return;
    last = now;
    float t = br_temp_celsius();
    s_temp_celsius = t;
    if (t < s_temp_min) s_temp_min = t;
    if (t > s_temp_max) s_temp_max = t;
}

/* ------------------------------------------------------------------ */
/* Per-core CPU load from FreeRTOS run-time counters                   */
/* ------------------------------------------------------------------ */

#include <FreeRTOS.h>
#include <task.h>

void cpu_load_poll(void)
{
    static uint32_t last_poll = 0;
    uint32_t now = br_millis();
    if (now - last_poll < 2000) return;  /* poll every 2s */
    last_poll = now;

    UBaseType_t count = uxTaskGetNumberOfTasks();
    TaskStatus_t *arr = pvPortMalloc(count * sizeof(TaskStatus_t));
    if (!arr) return;

    configRUN_TIME_COUNTER_TYPE total = 0;
    UBaseType_t n = uxTaskGetSystemState(arr, count, &total);
    if (n == 0 || total == 0) { vPortFree(arr); return; }

    configRUN_TIME_COUNTER_TYPE idle0 = 0, idle1 = 0;
    for (UBaseType_t i = 0; i < n; i++) {
        if (strcmp(arr[i].pcTaskName, "IDLE0") == 0) idle0 = arr[i].ulRunTimeCounter;
        if (strcmp(arr[i].pcTaskName, "IDLE1") == 0) idle1 = arr[i].ulRunTimeCounter;
    }
    vPortFree(arr);

    if (total > 0) {
        s_cpu_load[0] = (int)(100 - (idle0 * 100 / total));
        s_cpu_load[1] = (int)(100 - (idle1 * 100 / total));
        if (s_cpu_load[0] > 100) s_cpu_load[0] = 100;
        if (s_cpu_load[1] > 100) s_cpu_load[1] = 100;
        if (s_cpu_load[0] < 0) s_cpu_load[0] = 0;
        if (s_cpu_load[1] < 0) s_cpu_load[1] = 0;
    }
}

/* ------------------------------------------------------------------ */
/* WiFi multi-network failover                                         */
/* ------------------------------------------------------------------ */

#define WIFI_RETRIES_PER_NETWORK 3
#define WIFI_RETRY_INTERVAL_MS   5000

static int s_wifi_idx = 0;
static int s_wifi_retries = 0;
static bool s_wifi_started = false;
static uint32_t s_wifi_next_try = 0;
static bool s_wifi_connecting = false;

void wifi_tick(uint32_t now)
{
    if (s_cfg.wifi_count == 0) {
        static uint32_t last_w = 0;
        if ((uint32_t)(now - last_w) > 30000) { last_w = now; LOGW(TAG, "no wifi slots"); }
        return;
    }

    /* Already up: every 5 s verify we are still on the right network.
     * A successful join is logged once per transition. */
    if (br_wifi_connected()) {
        if (s_wifi_connecting) {
            s_wifi_connecting = false;
            LOGI(TAG, "WiFi connected");
        }
        return;
    }

    if (!s_wifi_started) {
        s_wifi_started = true;
        s_wifi_next_try = 0;   /* attempt immediately on boot */
    }
    if ((int32_t)(now - s_wifi_next_try) < 0) return;
    s_wifi_next_try = now + WIFI_RETRY_INTERVAL_MS;

    if (s_wifi_connecting) {
        /* Previous attempt produced no connection within the interval. */
        LOGW(TAG, "WiFi connect failed (attempt %d/%d)", s_wifi_retries,
             WIFI_RETRIES_PER_NETWORK);
    }

    /* Exhausted retries for this network -> advance to the next slot */
    if (s_wifi_retries >= WIFI_RETRIES_PER_NETWORK) {
        s_wifi_idx = (s_wifi_idx + 1) % s_cfg.wifi_count;
        s_wifi_retries = 0;
        LOGW(TAG, "switching to wifi net %d: %s", s_wifi_idx,
             s_cfg.wifi[s_wifi_idx].ssid);
    }

    wifi_net_t *net = &s_cfg.wifi[s_wifi_idx];
    br_wifi_apply_static(net->ip, net->gw, net->nm);
    LOGI(TAG, "WiFi connecting to %s (attempt %d/%d)", net->ssid,
         s_wifi_retries + 1, WIFI_RETRIES_PER_NETWORK);
    br_wifi_begin_async(net->ssid, net->pass);
    s_wifi_connecting = true;
    s_wifi_retries++;
}

int wifi_active_slot(void) { return s_wifi_idx; }

/* ------------------------------------------------------------------ */
/* Boot + main loop                                                    */
/* ------------------------------------------------------------------ */

void app_main(void)
{
    /* log_ring already inited in setup() to capture early wifi init */
    LOGI(BTAG, "=== dash2 START ===");

    /* built-in defaults until/unless config.txt loads */
    memset(&s_cfg, 0, sizeof(s_cfg));
    s_cfg.refresh_ms = 2000;
    s_cfg.serial_log = true;
    s_cfg.web_log = true;
    s_cfg.usb_msc = true;
    s_cfg.hid_seq_rnd_pct = 10;
    s_cfg.hid_per_rnd_pct = 1;
    s_cfg.hid_pressed_ms = 10;

    freertos_cli_init();
}

void app_poll(void)
{
    static bool bootstrapped = false;
    static uint32_t max_pass_us = 0;
    uint32_t now = br_millis();
    uint32_t pass_t0 = br_micros();

    /* drain the log ring to CDC/UART before anything else */
    br_serial_service();

    /* deferred reboot: reset_handler sets the flag, we act here so the
     * HTTP response is fully sent before reboot. */
    if (br_reboot_is_pending()) {
        br_reboot();
    }

    if (!bootstrapped) {
        bootstrapped = true;
        LOGI(BTAG, "bootstrap: app_main");
        app_main();
        br_wdt_feed();
        LOGI(BTAG, "bootstrap: http listen");
        /* Networking FIRST: storage must never gate connectivity. (When
         * the host has mounted our USB MSC drive, mount attempts stall
         * indefinitely — doing this after storage used to kill HTTP.) */
        br_http_listen();
        LOGI(BTAG, "bootstrap: storage");
        storage_bootstrap();
        br_wdt_feed();
        LOGI(BTAG, "boot complete (fs=%d)", fs_state());
        // auto-run CoreMark 1000 once to populate dashboard
        if (!coremark_is_running() && !coremark_is_done()) coremark_start(1000);
    }

    br_serial_webshell_poll();

    /* reset-on-terminal-open: RTS rising edge while port is open (forced).
     * Armed after 3s, scratch1 guards against reboot loops: if a terminal
     * auto-reopens after an RTS-triggered reboot, the rising edge would
     * fire again. We remember the reboot in scratch1 (survives watchdog
     * reset) and skip the check until the flag clears after 10 s. */
    if (uptime_s() > 60 && br_rts_open_edge()) {
        if (br_scratch1_get() != RTS_REBOOT_MAGIC) {
            br_scratch1_set(RTS_REBOOT_MAGIC);
            LOGI(BTAG, "reset requested (RTS)");
            br_reboot();
        }
    }
    if (br_scratch1_get() == RTS_REBOOT_MAGIC && uptime_s() > 10) {
        br_scratch1_set(0);
    }

    br_min_heap_update();
    br_fs_service();
    temp_tick(now);
    gpio_log_poll(now);
    hid_tick(now);
    coremark_poll(now);
    br_wdt_feed();

    /* Serve one HTTP client per pass so background work keeps running
     * even while a browser holds a socket open. */
    if (br_http_poll()) {
        http_serve_one(br_http_io(), NULL);
    }
    cpu_load_poll();
    uint32_t pass_us = br_micros() - pass_t0;
    if (pass_us > max_pass_us) max_pass_us = pass_us;
    /* catch blocking calls (wedged links) live */
    if (pass_us > 500000) {
        static uint32_t last_slow = 0;
        if (br_millis() - last_slow > 2000) {
            last_slow = br_millis();
            LOGW(BTAG, "slow pass %lu ms", (unsigned long)(pass_us / 1000));
        }
    }
    (void)now;
}
