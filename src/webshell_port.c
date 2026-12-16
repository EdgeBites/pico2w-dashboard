/* webshell_port.c - busybox-like command shell, ported from the c3dash
 * components/webshell/webshell.c for Pico 2W (no RTOS stats commands).
 * Exposes webshell_run(); HTTP plumbing lives in handlers.c (/shell).
 */
#include <stdio.h>
#include <string.h>
#include <stdlib.h>

#include "dash_api.h"
#include <FreeRTOS.h>
#include <task.h>
#include "FreeRTOS_CLI.h"


/* /data unavailable while host owns the drive or volume is offline */
static bool ws_blocked(char *out, size_t sz)
{
    if (br_usb_drive_active()) {
        snprintf(out, sz, "USB drive attached\n");
        return true;
    }
    if (!fs_ready()) {
        snprintf(out, sz,
                 fs_state() == FS_BROKEN ? "fs recovery needed\n"
                                         : "storage offline\n");
        return true;
    }
    return false;
}

typedef void (*shell_cmd_fn)(const char *args, char *out, size_t out_size);
typedef struct {
    const char *name;
    const char *help;
    shell_cmd_fn fn;
} shell_cmd_t;

static void cmd_help(const char *args, char *out, size_t sz);

static void cmd_free(const char *args, char *out, size_t sz)
{
    (void)args;
    snprintf(out, sz,
        "Total:   %lu KB\n"
        "Free:    %lu KB\n"
        "Min:     %lu KB\n",
        (unsigned long)(br_total_heap() / 1024),
        (unsigned long)(br_free_heap() / 1024),
        (unsigned long)(br_min_free_heap() / 1024));
}

static void cmd_uptime(const char *args, char *out, size_t sz)
{
    (void)args;
    uint32_t s = uptime_s();
    uint32_t d = s / 86400;
    uint32_t h = (s % 86400) / 3600;
    uint32_t m = (s % 3600) / 60;
    uint32_t sec = s % 60;
    snprintf(out, sz, "%lu days %02lu:%02lu:%02lu (%lu seconds)\n",
             (unsigned long)d, (unsigned long)h, (unsigned long)m,
             (unsigned long)sec, (unsigned long)s);
}

static void cmd_version(const char *args, char *out, size_t sz)
{
    (void)args;
    snprintf(out, sz, "dash2 (c3dash port), arduino-pico %s\n",
             br_core_version());
}

static void cmd_chip(const char *args, char *out, size_t sz)
{
    (void)args;
    uint64_t id = br_flash_unique_id64();
    snprintf(out, sz,
        "Chip: rp2350\n"
        "Cores: 2\n"
        "Flash: %u MB\n"
        "Unique ID: %08lx%08lx\n",
        br_flash_mb(),
        (unsigned long)(id >> 32), (unsigned long)(id & 0xffffffff));
}

static void cmd_temp(const char *args, char *out, size_t sz)
{
    (void)args;
    snprintf(out, sz, "Temperature: %.1f C\n", (double)s_temp_celsius);
}

static void cmd_cpu(const char *args, char *out, size_t sz)
{
    (void)args;
    snprintf(out, sz, "CPU: %ld MHz\n", (long)(br_cpu_hz() / 1000000));
}

static void cmd_df(const char *args, char *out, size_t sz)
{
    (void)args;
    if (ws_blocked(out, sz)) return;
    if (!br_fs_mount()) {
        snprintf(out, sz, "ERROR: filesystem not mounted\n");
        return;
    }
    uint64_t total = br_fs_total_bytes();
    uint64_t used = br_fs_used_bytes();
    snprintf(out, sz,
        "/data: %lu KB used, %lu KB free of %lu KB (%.1f%%)\n",
        (unsigned long)(used / 1024),
        (unsigned long)((total - used) / 1024),
        (unsigned long)(total / 1024),
        total ? ((double)used * 100.0 / (double)total) : 0.0);
}

typedef struct {
    char *out;
    size_t sz;
    int pos;
    int n;
} ls_ctx_t;

static void ls_cb(const char *name, size_t size, void *ud)
{
    ls_ctx_t *c = (ls_ctx_t *)ud;
    if (name[0] == '.') return;
    int w = snprintf(c->out + c->pos, c->sz - c->pos,
                     "%-32s %6lu bytes\n", name, (unsigned long)size);
    if (w > 0 && c->pos + w < (int)c->sz) c->pos += w;
    c->n++;
}

static void cmd_ls(const char *args, char *out, size_t sz)
{
    (void)args;
    if (ws_blocked(out, sz)) return;
    if (!br_fs_mount()) {
        snprintf(out, sz, "ERROR: cannot open /data\n");
        return;
    }
    ls_ctx_t ctx = { out, sz, 0, 0 };
    br_fs_list("/data", ls_cb, &ctx);
    if (ctx.n == 0) snprintf(out, sz, "(empty)\n");
}

static bool bad_filename(const char *a)
{
    return !a || !*a || strstr(a, "..") || strchr(a, '/') || strchr(a, '\\');
}

static void cmd_cat(const char *args, char *out, size_t sz)
{
    if (ws_blocked(out, sz)) return;
    if (bad_filename(args)) {
        snprintf(out, sz, "Usage: cat <filename>\n");
        return;
    }
    char path[128];
    snprintf(path, sizeof(path), "/data/%s", args);
    FILE *f = fopen(path, "r");
    if (!f) {
        snprintf(out, sz, "ERROR: file not found\n");
        return;
    }
    if (sz == 0) { fclose(f); return; }
    size_t n = fread(out, 1, sz - 1, f);
    out[n] = '\0';
    fclose(f);
}

static void cmd_rm(const char *args, char *out, size_t sz)
{
    if (ws_blocked(out, sz)) return;
    if (bad_filename(args)) {
        snprintf(out, sz, "Usage: rm <filename>\n");
        return;
    }
    char path[128];
    snprintf(path, sizeof(path), "/data/%s", args);
    if (remove(path) != 0) {
        snprintf(out, sz, "ERROR: not found\n");
        return;
    }
    snprintf(out, sz, "deleted %s\n", args);
}

static void cmd_reboot(const char *args, char *out, size_t sz)
{
    (void)args;
    snprintf(out, sz, "rebooting...\n");
    br_reboot();
}

static void cmd_id(const char *args, char *out, size_t sz)
{
    (void)args;
    snprintf(out, sz, "%s\n", br_wifi_mac());
}

static void cmd_gpio_read(const char *args, char *out, size_t sz)
{
    if (!args || !*args) {
        snprintf(out, sz, "Usage: gpio <pin>\n");
        return;
    }
    int pin = atoi(args);
    if (!dash_pin_valid(pin)) {
        snprintf(out, sz, "ERROR: pin not exposed\n");
        return;
    }
    int lvl = gpio_read_level(pin);
    snprintf(out, sz, "GPIO%d: %d\n", pin, lvl);
}

static void cmd_adc(const char *args, char *out, size_t sz)
{
    if (!args || !*args) {
        snprintf(out, sz, "Usage: adc <pin> (26-28)\n");
        return;
    }
    int pin = atoi(args);
    int raw = gpio_adc_raw(pin);
    if (raw < 0) {
        snprintf(out, sz, "ERROR: ADC pins are GP26/GP27/GP28\n");
        return;
    }
    int mv = raw * 3300 / 4095;
    snprintf(out, sz, "ADC%d: raw=%d mV=%d\n", pin, raw, mv);
}

static void cmd_wifi(const char *args, char *out, size_t sz)
{
    (void)args;
    if (!br_wifi_connected()) {
        snprintf(out, sz, "Not connected\n");
        return;
    }
    uint32_t ip = br_wifi_local_ip();
    const char *ssid = wifi_active_slot() < s_cfg.wifi_count
                           ? s_cfg.wifi[wifi_active_slot()].ssid : "?";
    snprintf(out, sz, "SSID: %s\nRSSI: %d dBm\nIP: %u.%u.%u.%u\n",
             ssid, br_wifi_rssi(),
             ip & 0xff, (ip >> 8) & 0xff, (ip >> 16) & 0xff,
             (ip >> 24) & 0xff);
}

static void cmd_log(const char *args, char *out, size_t sz)
{
    (void)args;
    snprintf(out, sz, "Use GET /log?since=0 for log output\n");
}

static void cmd_config(const char *args, char *out, size_t sz)
{
    if (!args || !*args) {
        snprintf(out, sz, "Usage: config <key>\n");
        return;
    }
    if (ws_blocked(out, sz)) return;
    const char *val = config_get_value(args);
    snprintf(out, sz, "%s=%s\n", args, val);
}

static void cmd_dmesg(const char *args, char *out, size_t sz)
{
    uint32_t since = 0;
    bool has_since = false;
    if (args && *args) {
        char *end = NULL;
        unsigned long v = strtoul(args, &end, 10);
        if (end != args) { since = (uint32_t)v; has_since = true; }
    }
    uint32_t total = log_ring_last_seq();
    if (total == 0) {
        snprintf(out, sz, "(no log entries)\n");
        return;
    }
    uint32_t cap = 128;
    uint32_t start_seq = total >= cap ? total - cap + 1 : 1;
    uint32_t from = has_since ? since + 1 : start_seq;
    if (from < start_seq) from = start_seq;
    if (from > total) from = total + 1;
    int pos = 0;
    out[0] = '\0';
    char line[192];
    for (uint32_t seq = from; seq <= total; seq++) {
        size_t n = log_ring_get(seq, line, sizeof(line));
        if (n == 0) continue;
        if (line[n-1] != '\n') line[n++] = '\n';
        line[n] = '\0';
        if (pos + (int)n >= (int)sz - 1) {
            int w = snprintf(out + pos, sz - pos, "... truncated (%u lines total, use dmesg %u)\n", (unsigned)total, (unsigned)total);
            if (w > 0) pos += w;
            break;
        }
        memcpy(out + pos, line, n);
        pos += (int)n;
        out[pos] = '\0';
    }
    if (pos == 0) {
        snprintf(out, sz, "(no log entries for since=%u)\n", (unsigned)since);
    }
}

static void cmd_cpuf(const char *args, char *out, size_t sz)
{
    if (!args || !*args) {
        snprintf(out, sz, "CPU: %lu MHz\nUsage: cpuf <48..600> (Apply instant, no save)\n", (unsigned long)(br_cpu_hz() / 1000000));
        return;
    }
    char *end = NULL;
    unsigned long mhz = strtoul(args, &end, 10);
    if (end == args || mhz < 48 || mhz > 600) {
        snprintf(out, sz, "ERROR: mhz %s out of range 48..600\n", args);
        return;
    }
    bool ok = br_cpu_set_mhz((uint32_t)mhz);
    if (ok) {
        snprintf(out, sz, "OK: CPU %lu MHz\n", (unsigned long)(br_cpu_hz() / 1000000));
        LOGI("shell", "cpuf %lu", mhz);
    } else {
        snprintf(out, sz, "ERROR: set %lu MHz failed\n", mhz);
    }
}

static void cmd_cpuv(const char *args, char *out, size_t sz)
{
    if (!args || !*args) {
        snprintf(out, sz, "VREG: %u mV\nUsage: cpuv <800..1300> (Apply instant, no save)\n", (unsigned int)br_vreg_mv());
        return;
    }
    char *end = NULL;
    unsigned long mv = strtoul(args, &end, 10);
    if (end == args || mv < 800 || mv > 1300) {
        snprintf(out, sz, "ERROR: mv %s out of range 800..1300\n", args);
        return;
    }
    bool ok = br_vreg_set_mv((uint16_t)mv);
    if (ok) {
        snprintf(out, sz, "OK: VREG %u mV\n", (unsigned int)br_vreg_mv());
        LOGI("shell", "cpuv %lu", mv);
    } else {
        snprintf(out, sz, "ERROR: set %lu mV failed\n", mv);
    }
}

static void cmd_coremark(const char *args, char *out, size_t sz)
{
    if (args && *args) {
        char *end = NULL;
        unsigned long iter = strtoul(args, &end, 10);
        if (end != args && (*end=='\0' || *end==' ' || *end=='\t')) {
            if (iter < 100) iter = 100;
            if (iter > 20000) iter = 20000;
            if (coremark_is_running()) {
                snprintf(out, sz, "CoreMark running %lu/%lu\n", (unsigned long)coremark_iter(), (unsigned long)iter);
                LOGI("shell", "%s", out);
                return;
            }
            if (!coremark_start((uint32_t)iter)) {
                snprintf(out, sz, "ERROR: coremark busy\n");
                LOGI("shell", "%s", out);
                return;
            }
            snprintf(out, sz, "CoreMark %lu iter started (non-blocking, poll via 'coremark')\n", iter);
            LOGI("shell", "%s", out);
            return;
        }
    }
    if (coremark_is_running()) {
        snprintf(out, sz, "CoreMark running %lu/%lu\n", (unsigned long)coremark_iter(), (unsigned long)coremark_iter());
        LOGI("shell", "%s", out);
        return;
    }
    if (coremark_is_done()) {
        snprintf(out, sz, "%s\n", coremark_out());
        LOGI("shell", "%s", out);
        return;
    }
    // idle, start default 100 (coremark 100)
    if (!coremark_start(100)) {
        snprintf(out, sz, "ERROR: coremark busy\n");
        LOGI("shell", "%s", out);
        return;
    }
    snprintf(out, sz, "CoreMark 100 iter started (non-blocking, poll via 'coremark')\n");
    LOGI("shell", "%s", out);
}

static const char *task_state_name(eTaskState state)
{
    switch (state) {
        case eRunning:   return "Running";
        case eReady:     return "Ready";
        case eBlocked:   return "Blocked";
        case eSuspended: return "Suspend";
        case eDeleted:   return "Deleted";
        default:         return "?";
    }
}

static void cmd_ps(const char *args, char *out, size_t sz)
{
    (void)args;
    UBaseType_t task_count = uxTaskGetNumberOfTasks();
    TaskStatus_t *arr = pvPortMalloc(task_count * sizeof(TaskStatus_t));
    if (!arr) {
        snprintf(out, sz, "out of memory\n");
        return;
    }
    configRUN_TIME_COUNTER_TYPE total_time = 0;
    UBaseType_t n = uxTaskGetSystemState(arr, task_count, &total_time);

    int pos = snprintf(out, sz, "%-14s %-8s %5s %6s  %s\n",
                       "Name", "State", "Prio", "CPU%", "MinFree");
    if (n > 0 && total_time > 0) {
        configRUN_TIME_COUNTER_TYPE total_div100 = total_time / 100;
        for (UBaseType_t i = 0; i < n; i++) {
            uint32_t pct = 0;
            if (total_div100 > 0)
                pct = arr[i].ulRunTimeCounter / total_div100;
            if (pct > 99) pct = 99;
            int written = snprintf(out + pos, sz - pos,
                "%-14s %-8s %5u  %2u%% %5u\n",
                arr[i].pcTaskName,
                task_state_name(arr[i].eCurrentState),
                (unsigned)arr[i].uxBasePriority,
                (unsigned)pct,
                (unsigned)arr[i].usStackHighWaterMark);
            if (written > 0 && pos + written < (int)sz) pos += written;
        }
    }
    vPortFree(arr);
}

static const shell_cmd_t s_commands[] = {
    { "help",   "List all commands",          cmd_help },
    { "free",   "Heap free info",             cmd_free },
    { "uptime", "Time since boot",            cmd_uptime },
    { "ver",    "Firmware/core version",      cmd_version },
    { "chip",   "Chip model/cores/flash",     cmd_chip },
    { "temp",   "Internal temperature",       cmd_temp },
    { "cpu",    "CPU frequency MHz",          cmd_cpu },
    { "cpuf", "Set CPU freq (cpuf <48..600>)", cmd_cpuf },
    { "cpuv", "Set VREG mV (cpuv <800..1300>)", cmd_cpuv },
    { "df",     "Filesystem usage",           cmd_df },
    { "ls",     "List files on /data",        cmd_ls },
    { "cat",    "Read file (cat <file>)",     cmd_cat },
    { "rm",     "Delete file (rm <file>)",    cmd_rm },
    { "reboot", "Restart device",             cmd_reboot },
    { "id",     "MAC address",                cmd_id },
    { "gpio",   "Read GPIO (gpio <pin>)",     cmd_gpio_read },
    { "adc",    "Read ADC (adc <pin>)",       cmd_adc },
    { "wifi",   "WiFi status",                cmd_wifi },
    { "log",    "Log endpoint info",          cmd_log },
    { "dmesg",  "Dump log buffer",            cmd_dmesg },
    { "config", "Read config (config <key>)", cmd_config },
    { "coremark", "CoreMark bench (coremark [iter])", cmd_coremark },
    { "ps",     "Task list (state/stack/priority)",  cmd_ps },
    { NULL, NULL, NULL }
};

static void cmd_help(const char *args, char *out, size_t sz)
{
    (void)args;
    int pos = 0;
    for (const shell_cmd_t *c = s_commands; c->name; c++) {
        if (strcmp(c->name, "help") == 0) continue;
        int written =
            snprintf(out + pos, sz - pos, "%-10s %s\n", c->name, c->help);
        if (written > 0 && pos + written < (int)sz) pos += written;
    }
    // Append FreeRTOS CLI commands (tasks/runtime/stack etc) from CLI table
    {
        // Use CLI help via process command to avoid hardcoding
        char cliOut[512];
        const char *helpCmd = "help";
        BaseType_t more = pdTRUE;
        // Reset CLI help iteration by calling with fresh state – FreeRTOS CLI keeps static pxCommand, so we need to drain
        // First call will return first help entry, subsequent calls continue
        size_t off = 0;
        // Ensure we start fresh: call until previous help finished – but help state is static, so just loop
        while (more == pdTRUE && pos + 64 < (int)sz) {
            char chunk[256];
            more = FreeRTOS_CLIProcessCommand(helpCmd, chunk, sizeof(chunk));
            size_t n = strlen(chunk);
            if (n) {
                // chunk already contains help lines like "help:\r\n ..." – append
                int w = snprintf(out + pos, sz - pos, "%s", chunk);
                if (w > 0) pos += w;
                else break;
            }
            if (more == pdFALSE) break;
        }
        (void)cliOut;
    }
}

void webshell_run(const char *input, char *out, size_t sz)
{
    while (*input == ' ' || *input == '\t') input++;
    if (*input == '\0') {
        snprintf(out, sz, "Type 'help' for commands\n");
        return;
    }

    char buf[256];
    snprintf(buf, sizeof(buf), "%s", input);
    char *cmd = buf;
    char *args = strchr(buf, ' ');
    if (args) {
        *args = '\0';
        args++;
        while (*args == ' ') args++;
    }

    for (const shell_cmd_t *c = s_commands; c->name; c++) {
        if (strcmp(cmd, c->name) == 0) {
            c->fn(args, out, sz);
            return;
        }
    }
    // Fallback to FreeRTOS+CLI (tasks/runtime/stack etc, and its help)
    {
        out[0] = '\0';
        BaseType_t more = FreeRTOS_CLIProcessCommand(input, out, sz);
        if (strncmp(out, "Command not recognised", 22) != 0) {
            size_t off = strlen(out);
            while (more == pdTRUE && off + 64 < sz) {
                char *next = out + off;
                size_t rem = sz - off;
                next[0] = '\0';
                more = FreeRTOS_CLIProcessCommand(input, next, rem);
                off = strlen(out);
                if (more == pdFALSE) break;
            }
            return;
        }
    }
    snprintf(out, sz, "Unknown command: %s\nType 'help' for commands\n", cmd);
}
