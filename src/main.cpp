/* main.cpp - Arduino glue for dash2 (Pico 2W).
 *
 * The only C++ translation unit in the project: implements setup()/loop()
 * and the br_* bridges declared in dash_api.h. All application logic lives
 * in src/*.c.
 *
 * Build: rp2040:rp2040:rpipico2w usbstack=tinyusb (Serial = TinyUSB CDC),
 * flash=2097152_524288 (512KB FS region).
 *
 * Networking: native CYW43 via arduino-pico WiFi.h (no ESP-AT module).
 * WiFiServer(80) accepts clients; httpd.c serves one request per poll.
 *
 * Storage: direct-mapped FAT over the FS region (FatFS non-FTL mode). The
 * volume is pre-formatted at build time (see Makefile format-fs targets);
 * the firmware only mounts. An always-attached USB mass-storage drive
 * exposes the same blocks to the host via TinyUSB MSC.
 */

#include <Adafruit_TinyUSB.h>
#include <Arduino.h>
#include <WiFi.h>
#include <FatFS.h>
#include <VFS.h>
#include "diskio.h"
#include <hardware/pwm.h>
#include <hardware/clocks.h>
#include <hardware/flash.h>
#include <hardware/watchdog.h>
#include <hardware/sync.h>
#include <hardware/vreg.h>
#if __has_include(<hardware/regs/ssi.h>)
#include <hardware/regs/ssi.h>
#endif
#if __has_include(<hardware/regs/addressmap.h>)
#include <hardware/regs/addressmap.h>
#endif

// Flash XIP divisor = 4 (clk_sys/4) on RP2040 SSI; informational on RP2350 QMI.
#ifndef PICO_FLASH_SPI_CLKDIV
#define PICO_FLASH_SPI_CLKDIV 4
#endif
#ifndef PICO_RP2350
static_assert(PICO_FLASH_SPI_CLKDIV == 4, "PICO_FLASH_SPI_CLKDIV must be 4 (ssi_baudr=4)");
#endif

extern "C" {
#include "dash_api.h"
}

/* Single core — no cross-core log lock needed, use IRQ disable */

/* ------------------------------------------------------------------ */
/* Networking: native CYW43 (arduino-pico WiFi.h)                      */
/* HTTP via WiFiServer/WiFiClient, served one request per app_poll().  */
/* ------------------------------------------------------------------ */

static WiFiServer s_server(80);
static bool s_wifi_inited = false;
static bool s_srv_begun = false;

static WiFiClient s_http_cli;
static bool s_http_cli_active = false;

dev_config_t s_cfg;

/* ------------------------------------------------------------------ */
/* Pin table exposed by the dashboard                                  */
/* ------------------------------------------------------------------ */

/* Pin table exposed by the dashboard (Pico 2W usable pins).
 * GP23/GP24/GP25 excluded: CYW43 control + SMPS power-save on Pico 2W. */
const dash_pin_t s_dash_pins[] = {
    {0, false},  {1, false},
    {2, false},  {3, false},  {4, false},  {5, false},
    {6, false},  {7, false},  {8, false},  {9, false},
    {10, false}, {11, false}, {12, false}, {13, false},
    {14, false}, {15, false}, {16, false}, {17, false},
    {18, false}, {19, false}, {20, false}, {21, false},
    {22, false},
    {26, true},  {27, true},  {28, true},
};
const int s_dash_pin_count = (int)(sizeof(s_dash_pins) / sizeof(s_dash_pins[0]));

bool dash_pin_valid(int gpio) { return dash_pin_index(gpio) >= 0; }

int dash_pin_index(int gpio)
{
    for (int i = 0; i < s_dash_pin_count; i++)
        if (s_dash_pins[i].gpio == gpio) return i;
    return -1;
}

/* ------------------------------------------------------------------ */
/* Bridge: WiFi — native CYW43 (arduino-pico WiFi.h)                    */
/* ------------------------------------------------------------------ */

/* Non-blocking connect: kicks off WiFi.begin() and returns immediately.
 * wifi_tick() in dash_main.c polls br_wifi_connected(); the CYW43 driver
 * joins in the background. */
void br_wifi_begin_async(const char *ssid, const char *pass)
{
    if (!s_wifi_inited) return;
    if (br_wifi_connected()) return;
    WiFi.begin(ssid, pass);
    br_wifi_status_invalidate();
}

// Cached WiFi.status() to avoid hammering the CYW43 driver from loop().
// Throttle to 1 Hz; callers needing immediate refresh can use br_wifi_status_refresh().
static uint32_t s_wifi_status_ms = 0;
static uint8_t  s_wifi_status_cached = WL_IDLE_STATUS;
static bool     s_wifi_status_valid = false;

extern "C" uint8_t br_wifi_status_cached(void) {
    if (!s_wifi_inited) return WL_NO_MODULE;
    uint32_t now = millis();
    if (s_wifi_status_valid && (uint32_t)(now - s_wifi_status_ms) < 1000) {
        return s_wifi_status_cached;
    }
    uint8_t st = WiFi.status();
    s_wifi_status_cached = st;
    s_wifi_status_ms = now;
    s_wifi_status_valid = true;
    return st;
}

extern "C" uint8_t br_wifi_status_refresh(void) {
    if (!s_wifi_inited) return WL_NO_MODULE;
    uint8_t st = WiFi.status();
    s_wifi_status_cached = st;
    s_wifi_status_ms = millis();
    s_wifi_status_valid = true;
    return st;
}

extern "C" void br_wifi_status_invalidate(void) {
    s_wifi_status_valid = false;
}

extern "C" bool br_wifi_connected(void) { return br_wifi_status_cached() == WL_CONNECTED; }

int8_t br_wifi_rssi(void)
{
    if (!s_wifi_inited || br_wifi_connected() == false) return 0;
    return (int8_t)WiFi.RSSI();
}

const char *br_wifi_mac(void)
{
    static char buf[18];
    uint8_t mac[6] = {0};
    if (s_wifi_inited) WiFi.macAddress(mac);
    snprintf(buf, sizeof(buf), "%02X:%02X:%02X:%02X:%02X:%02X",
             mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
    return buf;
}

uint32_t br_wifi_local_ip(void)
{
    if (!s_wifi_inited || br_wifi_connected() == false) return 0;
    return (uint32_t)WiFi.localIP();
}

void br_wifi_apply_static(uint32_t ip, uint32_t gw, uint32_t nm)
{
    if (!s_wifi_inited) return;
    if (ip == 0) {
        /* back to DHCP (AT firmware default unless CIPSTA was set) */
        WiFi.config(IPAddress((uint32_t)0));
        return;
    }
    WiFi.config(IPAddress(ip), IPAddress(8, 8, 8, 8), IPAddress(gw),
                IPAddress(nm));
}


/* ------------------------------------------------------------------ */
/* Bridge: filesystem (direct-mapped FAT + POSIX stdio via VFS)        */
/* ------------------------------------------------------------------ */

static bool s_fs_mounted = false;

bool br_fs_mount(void)
{
    if (s_fs_mounted) return true;
    /* Direct-mapped FAT: LBA N = erase block N, no FTL tables.
     * The volume comes pre-formatted from the build (dash2_full.uf2);
     * a recovery format only ever happens via POST /storage_reset_fs. */
    FatFSConfig cfg(false /*autoFormat*/, false /*useFTL*/);
    FatFS.setConfig(cfg);
    if (!FatFS.begin()) {
        return false;
    }
    VFS.map("/data", FatFS);
    s_fs_mounted = true;
    return true;
}

bool br_fs_format(void)
{
    /* caller must have armed the watchdog; drop caches first */
    FatFS.end();
    s_fs_mounted = false;
    return FatFS.format() && br_fs_mount();
}

/* Workaround: FatFS.h info() hardcodes 512 bytes/sector but the volume
 * uses 4096-byte sectors (mkfs.fat -S 4096). Reported sizes are 8x too
 * small until the upstream library is fixed. */
#define FAT_SECTOR_REPORT_SCALE 8  /* 4096 / 512 */

uint64_t br_fs_total_bytes(void)
{
    fs::FSInfo i;
    if (FatFS.info(i)) return i.totalBytes * FAT_SECTOR_REPORT_SCALE;
    return 0;
}

uint64_t br_fs_used_bytes(void)
{
    fs::FSInfo i;
    if (FatFS.info(i)) return i.usedBytes * FAT_SECTOR_REPORT_SCALE;
    return 0;
}

bool br_fs_list(const char *path, fs_list_cb cb, void *ud)
{
    // Use FatFS C API directly (f_opendir, f_readdir) on the FatFS volume root "/"
    // FatFS is mounted at /data via VFS.map("/data", FatFS), but the FatFS volume root is "/"
    fatfs::DIR dir;
    fatfs::FRESULT fr = fatfs::f_opendir(&dir, "/");
    if (fr != fatfs::FR_OK) {
        LOGW("http", "br_fs_list: f_opendir failed: %d", (int)fr);
        return false;
    }
    fatfs::FILINFO fno;
    int count = 0;
    for (;;) {
        fatfs::FRESULT fr = fatfs::f_readdir(&dir, &fno);
        if (fr != fatfs::FR_OK || fno.fname[0] == 0) break;
        const char *nm = fno.fname;
        // skip . and ..
        if (!strcmp(nm, ".") || !strcmp(nm, "..")) continue;
        // normalize to lower-case so SFN CONFIG.TXT → config.txt (2 lower)
        char lower[64];
        size_t i = 0;
        for (; i + 1 < sizeof(lower) && nm[i]; i++) {
            char c = nm[i];
            if (c >= 'A' && c <= 'Z') c = c - 'A' + 'a';
            lower[i] = c;
        }
        lower[i] = '\0';
        size_t sz = (fno.fattrib & 0x10) ? 0 : (size_t)fno.fsize;  // 0x10 = AM_DIR
        cb(lower, sz, ud);
        count++;
    }
    fatfs::f_closedir(&dir);
    return true;
}

/* ------------------------------------------------------------------ */
/* USB mass-storage drive: expose the FAT volume to the host.          */
/* Always attached; while a host has it mounted, br_usb_drive_active() */
/* gates all device-side /data access to avoid FAT corruption.         */
/* Compile with NOMSC=1 to build without any of this.                  */
/*                                                                     */
/* Geometry: the volume is direct-mapped FAT with 4096-byte erase      */
/* sectors (FatFS non-FTL diskio LBA unit). TinyUSB streams SCSI       */
/* READ10/WRITE10 in CFG_TUD_MSC_EP_BUFSIZE (512) byte chunks and the  */
/* Arduino wrapper drops the intra-block offset, so we advertise plain */
/* 512-byte logical blocks: chunks then never carry an offset, and     */
/* host LBAs translate to byte addresses over the raw region here.     */
/* Host writes are staged in small RAM slots and committed to flash    */
/* from br_fs_service() on the main loop - never mid-transfer - so no  */
/* USB blackout can occur inside a BOT data phase.                     */
/* ------------------------------------------------------------------ */

#ifndef DASH_NO_MSC

#define MSC_LBA_SZ   512u               /* advertised to host */
#define MSC_EB_SZ    4096u              /* erase block == volume sector */
#define MSC_SLOTS    4                  /* write-back cache slots */
#define MSC_BREAK_US 500000u            /* pathological callback latency */

typedef struct {
    bool valid;
    bool dirty;
    uint32_t eb;                        /* erase-block index in region */
    uint32_t stamp;                     /* LRU */
    uint8_t data[MSC_EB_SZ];
} msc_slot_t;

static Adafruit_USBD_MSC s_usb_msc;
static volatile bool s_msc_begun = false;

/* HID keyboard */
static const uint8_t s_hid_report_desc[] = { TUD_HID_REPORT_DESC_KEYBOARD() };
static Adafruit_USBD_HID s_hid;
static volatile bool s_hid_begun = false;
static volatile bool s_fs_dirty = false;   /* host wrote; device caches stale */
static volatile bool s_flush_req = false;  /* WRITE10 done -> commit soon */
static volatile bool s_msc_broken = false; /* circuit breaker latched */
static msc_slot_t s_slots[MSC_SLOTS];
static uint32_t s_slot_stamp = 0;
static uint32_t s_eb_count = 0;            /* region size in erase blocks */
static volatile uint32_t s_msc_max_cb_us = 0;

bool br_usb_drive_active(void)
{
    return s_msc_begun && !s_msc_broken && TinyUSBDevice.mounted();
}

static void msc_cb_time(uint32_t t0)
{
    uint32_t dt = br_micros() - t0;
    if (dt > s_msc_max_cb_us) s_msc_max_cb_us = dt;
}

/* straight read from the XIP-mapped region through FatFS diskio,
 * handling partial erase blocks via one shared bounce buffer */
static void msc_read_flash(uint64_t addr, uint8_t *dst, uint32_t len)
{
    static uint8_t bounce[MSC_EB_SZ];
    while (len) {
        uint32_t eb = (uint32_t)(addr / MSC_EB_SZ);
        uint32_t off = (uint32_t)(addr % MSC_EB_SZ);
        uint32_t chunk = MSC_EB_SZ - off;
        if (chunk > len) chunk = len;
        if (off == 0 && chunk == MSC_EB_SZ) {
            fatfs::disk_read(0, dst, eb, 1);
        } else {
            fatfs::disk_read(0, bounce, eb, 1);
            memcpy(dst, bounce + off, chunk);
        }
        dst += chunk;
        addr += chunk;
        len -= chunk;
    }
}

static bool msc_commit_slot(unsigned i)
{
    msc_slot_t *sl = &s_slots[i];
    if (!sl->valid || !sl->dirty) return true;

    /* skip erase+program when content already matches (FAT churn is
     * mostly idempotent sector rewrites) */
    static uint8_t cur[MSC_EB_SZ];
    if (fatfs::disk_read(0, cur, sl->eb, 1) == fatfs::RES_OK &&
        memcmp(cur, sl->data, MSC_EB_SZ) == 0) {
        sl->dirty = false;
        return true;
    }

    if (fatfs::disk_write(0, sl->data, sl->eb, 1) != fatfs::RES_OK)
        return false;
    sl->dirty = false;
    s_fs_dirty = true;
    return true;
}

static void msc_commit_all(void)
{
    for (unsigned i = 0; i < MSC_SLOTS; i++) msc_commit_slot(i);
}

static void msc_commit_next(void)
{
    msc_slot_t *best = NULL;
    for (unsigned i = 0; i < MSC_SLOTS; i++) {
        msc_slot_t *sl = &s_slots[i];
        if (sl->valid && sl->dirty &&
            (!best || sl->stamp < best->stamp))
            best = sl;
    }
    if (best) msc_commit_slot((unsigned)(best - s_slots));
}

static unsigned msc_dirty_count(void)
{
    unsigned n = 0;
    for (unsigned i = 0; i < MSC_SLOTS; i++)
        if (s_slots[i].valid && s_slots[i].dirty) n++;
    return n;
}

/* fetch slot for erase block eb, loading/evicting as needed.
 * Only ever called from MSC callback context (serialized by USB.mutex). */
static msc_slot_t *msc_slot_for(uint32_t eb)
{
    msc_slot_t *free_slot = NULL, *victim = NULL;
    for (unsigned i = 0; i < MSC_SLOTS; i++) {
        msc_slot_t *sl = &s_slots[i];
        if (sl->valid && sl->eb == eb) {
            sl->stamp = ++s_slot_stamp;
            return sl;
        }
        if (!sl->valid && !free_slot) free_slot = sl;
        if (!victim || sl->stamp < victim->stamp) victim = sl;
    }
    msc_slot_t *sl = free_slot ? free_slot : victim;
    if (sl->valid && sl->dirty)
        msc_commit_slot((unsigned)(sl - s_slots));  /* bounded flush */
    sl->valid = true;
    sl->dirty = false;
    sl->eb = eb;
    fatfs::disk_read(0, sl->data, eb, 1);           /* RMW fill */
    sl->stamp = ++s_slot_stamp;
    return sl;
}

static int32_t msc_rd(uint32_t lba, void *buffer, uint32_t bufsize)
{
    uint32_t t0 = br_micros();
    if ((uint64_t)lba * MSC_LBA_SZ + bufsize >
        (uint64_t)s_eb_count * MSC_EB_SZ) {
        msc_cb_time(t0);
        return -1;
    }

    uint64_t addr = (uint64_t)lba * MSC_LBA_SZ;
    uint8_t *dst = (uint8_t *)buffer;
    uint32_t left = bufsize;
    while (left) {
        uint32_t eb = (uint32_t)(addr / MSC_EB_SZ);
        uint32_t off = (uint32_t)(addr % MSC_EB_SZ);
        uint32_t chunk = MSC_EB_SZ - off;
        if (chunk > left) chunk = left;

        msc_slot_t *hit = NULL;
        for (unsigned i = 0; i < MSC_SLOTS; i++)
            if (s_slots[i].valid && s_slots[i].eb == eb) {
                hit = &s_slots[i];
                break;
            }
        if (hit) memcpy(dst, hit->data + off, chunk);
        else msc_read_flash(addr, dst, chunk);

        dst += chunk;
        addr += chunk;
        left -= chunk;
    }
    msc_cb_time(t0);
    return (int32_t)bufsize;
}

static int32_t msc_wr(uint32_t lba, uint8_t *buffer, uint32_t bufsize)
{
    uint32_t t0 = br_micros();
    if ((uint64_t)lba * MSC_LBA_SZ + bufsize >
        (uint64_t)s_eb_count * MSC_EB_SZ) {
        msc_cb_time(t0);
        return -1;
    }

    /* stage into cache only - flash work happens in br_fs_service(),
     * keeping this callback (inside the BOT data phase) fast */
    uint64_t addr = (uint64_t)lba * MSC_LBA_SZ;
    uint32_t left = bufsize;
    while (left) {
        uint32_t eb = (uint32_t)(addr / MSC_EB_SZ);
        uint32_t off = (uint32_t)(addr % MSC_EB_SZ);
        uint32_t chunk = MSC_EB_SZ - off;
        if (chunk > left) chunk = left;

        msc_slot_t *sl = msc_slot_for(eb);
        memcpy(sl->data + off, buffer, chunk);
        sl->dirty = true;

        buffer += chunk;
        addr += chunk;
        left -= chunk;
    }
    s_fs_dirty = true;
    msc_cb_time(t0);
    return (int32_t)bufsize;
}

static void msc_flush(void)
{
    /* WRITE10 command complete: ask the main loop to commit promptly */
    s_flush_req = true;
}

static bool msc_start_stop(uint8_t power_condition, bool start, bool load_eject)
{
    (void)power_condition;
    (void)start;
    if (load_eject) {
        /* Host ejected the drive: commit all dirty slots immediately */
        msc_commit_all();
    }
    return true;
}

/* ------------------------------------------------------------------ */
/* USB re-enumeration state machine (non-blocking)                    */
/* ------------------------------------------------------------------ */

typedef enum {
    USB_REENUM_IDLE = 0,
    USB_REENUM_DETACHED,
    USB_REENUM_WAITING,
} usb_reenum_state_t;

static usb_reenum_state_t s_usb_reenum_state = USB_REENUM_IDLE;
static uint32_t s_usb_reenum_deadline = 0;
static bool s_usb_reenum_pending = false;

static void usb_reenum_begin(void)
{
    if (s_usb_reenum_state != USB_REENUM_IDLE) return;
    if (!TinyUSBDevice.mounted()) return;
    TinyUSBDevice.detach();
    s_usb_reenum_state = USB_REENUM_DETACHED;
    s_usb_reenum_deadline = br_millis() + 10;
}

static void usb_reenum_poll(void)
{
    switch (s_usb_reenum_state) {
    case USB_REENUM_IDLE:
        break;
    case USB_REENUM_DETACHED:
        if ((int32_t)(br_millis() - s_usb_reenum_deadline) >= 0) {
            TinyUSBDevice.attach();
            s_usb_reenum_state = USB_REENUM_IDLE;
        }
        break;
    default:
        s_usb_reenum_state = USB_REENUM_IDLE;
        break;
    }
}

void br_usb_drive_begin(void)
{
    if (s_msc_begun) return;

    /* Works with or without a mounted volume: non-FTL diskio maps the
     * raw region, so a broken/garbage volume still shows up at the host
     * as an unformatted disk that can be formatted natively. */
    fatfs::disk_initialize(0);
    fatfs::LBA_t eb_count = 0;
    fatfs::disk_ioctl(0, GET_SECTOR_COUNT, &eb_count);   /* 4KB units */
    s_eb_count = (uint32_t)eb_count;
    if (!s_eb_count) s_eb_count = 128;                   /* 512 KB fallback */

    s_usb_msc.setID("Pico2W", "DashData", "1.0");
    s_usb_msc.setReadWriteCallback(msc_rd, msc_wr, msc_flush);
    s_usb_msc.setStartStopCallback(msc_start_stop);
    s_usb_msc.setCapacity(s_eb_count * (MSC_EB_SZ / MSC_LBA_SZ), MSC_LBA_SZ);
    s_usb_msc.setUnitReady(true);
    s_usb_msc.begin();

    /* If the host already enumerated us (e.g. CDC only), defer a
     * re-enumeration so the new MSC interface shows up. */
    if (TinyUSBDevice.mounted()) {
        usb_reenum_begin();
    }
    s_msc_begun = true;
}

void br_hid_begin(void)
{
    if (s_hid_begun) return;

    s_hid.setReportDescriptor(s_hid_report_desc, sizeof(s_hid_report_desc));
    s_hid.begin();

    if (TinyUSBDevice.mounted()) {
        usb_reenum_begin();
    }
    s_hid_begun = true;
}

bool br_hid_ready(void)
{
    return s_hid_begun && s_hid.ready();
}

void br_hid_send(uint8_t keycode)
{
    if (!s_hid_begun || !s_hid.ready()) return;
    uint8_t report[6] = {0};
    report[0] = keycode;
    s_hid.keyboardReport(0, 0, report);
}

void br_hid_release(void)
{
    if (!s_hid_begun || !s_hid.ready()) return;
    s_hid.keyboardRelease(0);
}

void br_fs_service(void)
{
    if (!s_msc_begun) return;

    bool mounted = TinyUSBDevice.mounted();

    /* circuit breaker: a single MSC callback that takes >0.5s means the
     * flash layer is wedging the USB task; sacrifice the drive instead
     * of the host controller (some xHCs die recovering hung endpoints) */
    if (mounted && !s_msc_broken && s_msc_max_cb_us > MSC_BREAK_US) {
        s_msc_broken = true;
        LOGW("usb", "cb latency %luus > %luus - detaching USB drive",
             (unsigned long)s_msc_max_cb_us, (unsigned long)MSC_BREAK_US);
        msc_commit_all();
        FatFS.end();
        FatFS.begin();
        s_fs_dirty = false;
        TinyUSBDevice.detach();
        return;
    }

    if (!mounted) {
        /* host unplugged: commit leftovers once, then purge device-side
         * FAT caches before handing the volume back to application code */
        if (msc_dirty_count()) msc_commit_all();
        if (s_fs_dirty) {
            FatFS.end();
            FatFS.begin();
            s_fs_dirty = false;
        }
        s_flush_req = false;
        s_msc_max_cb_us = 0;
        return;
    }

    /* bound unsynced host writes: one oldest-dirty slot per pass, all
     * of them right after a WRITE10 completes */
    if (s_flush_req) {
        s_flush_req = false;
        msc_commit_all();
    } else if (msc_dirty_count()) {
        msc_commit_next();
    }
}

#else  /* DASH_NO_MSC */

bool br_usb_drive_active(void) { return false; }
void br_usb_drive_begin(void) {}
void br_fs_service(void) {}

#endif /* DASH_NO_MSC */

/* ------------------------------------------------------------------ */
/* Bridge: watchdog / scratch / cross-core lock                        */
/* ------------------------------------------------------------------ */

/* Single core, single context: all ring/log access is cooperative on the
 * main loop (no ISR producer exists), so no locking of any kind is needed.
 * The former critical_section / save_and_disable_interrupts locks caused
 * a nested-disable hang that killed USB and left the board unreachable. */
void br_cs_init(void) {}
void br_lock(void) {}
void br_unlock(void) {}

void br_wdt_enable(uint32_t ms) { watchdog_enable(ms, 1 /*pause on debug*/); }
void br_wdt_feed(void) { watchdog_update(); }

uint32_t br_scratch0_get(void) { return watchdog_hw->scratch[0]; }
void br_scratch0_set(uint32_t v) { watchdog_hw->scratch[0] = v; }
uint32_t br_scratch1_get(void) { return watchdog_hw->scratch[1]; }
/* scratch2/3: boot-life counter + watchdog-reset marker (diagnostics).
 * Scratch survives WDT reset, cleared on power-on. */
#define WDT_LIFE_MAGIC 0x57445421u   /* "WDT!" */
static bool s_prev_life_wdt = false;
uint32_t br_boot_life(void)
{
    uint32_t n = watchdog_hw->scratch[2];
    s_prev_life_wdt = (watchdog_hw->scratch[3] == WDT_LIFE_MAGIC);
    if (n == 0 || n == 0xFFFFFFFFu || !s_prev_life_wdt) n = 0;  /* fresh power-on */
    n++;
    watchdog_hw->scratch[2] = n;
    return n;
}
bool br_prev_life_wdt(void) { return s_prev_life_wdt; }
void br_mark_wdt_life(void) { watchdog_hw->scratch[3] = WDT_LIFE_MAGIC; }
void br_scratch1_set(uint32_t v) { watchdog_hw->scratch[1] = v; }

/* ------------------------------------------------------------------ */
/* Bridge: GPIO / PWM / ADC                                            */
/* ------------------------------------------------------------------ */

void br_gpio_output(int pin, int level)
{
    pinMode(pin, OUTPUT);
    digitalWrite(pin, level ? HIGH : LOW);
}

void br_gpio_input(int pin, bool pullup)
{
    pinMode(pin, pullup ? INPUT_PULLUP : INPUT);
}

int br_gpio_read(int pin)
{
    return digitalRead(pin);
}

static bool s_pwm_active[30];

bool br_pwm_start(int pin, int freq_hz, int duty_pct)
{
    if (pin < 0 || pin > 29) return false;
    if (freq_hz < 1) freq_hz = 1;
    if (freq_hz > 40000) freq_hz = 40000;

    float clk = (float)clock_get_hz(clk_sys);       /* 125 MHz default */
    uint32_t period = (uint32_t)(clk / (float)freq_hz);
    if (period < 4) period = 4;

    float div = 1.0f;
    uint32_t top = period - 1;
    while (top > 65535 && div < 255.0f) {
        div *= 2.0f;
        top = (uint32_t)((float)period / div) - 1;
    }
    if (top < 2) top = 2;

    uint slice = pwm_gpio_to_slice_num((uint)pin);
    uint chan = pwm_gpio_to_channel((uint)pin);
    pwm_config c = pwm_get_default_config();
    pwm_config_set_clkdiv(&c, div);
    pwm_config_set_wrap(&c, top);

    gpio_set_function((uint)pin, GPIO_FUNC_PWM);
    pwm_init(slice, &c, true);
    uint32_t level = (uint32_t)(((uint64_t)(top + 1) * (uint32_t)duty_pct) / 100);
    if (level > top) level = top;
    pwm_set_chan_level(slice, chan, level);
    s_pwm_active[pin] = true;
    return true;
}

void br_pwm_stop(int pin)
{
    if (pin < 0 || pin > 29 || !s_pwm_active[pin]) return;
    uint slice = pwm_gpio_to_slice_num((uint)pin);
    pwm_set_enabled(slice, false);
    s_pwm_active[pin] = false;
}

int br_adc_read(int pin)
{
    if (pin < 26 || pin > 28) return -1;
    return analogRead(pin);
}

/* ------------------------------------------------------------------ */
/* Bridge: misc system                                                 */
/* ------------------------------------------------------------------ */

static uint32_t s_min_free_heap = 0;

uint32_t br_millis(void) { return millis(); }
uint32_t br_micros(void) { return micros(); }

float br_temp_celsius(void) { return analogReadTemp(); }

uint32_t br_free_heap(void) { return (uint32_t)rp2040.getFreeHeap(); }
uint32_t br_total_heap(void) { return (uint32_t)rp2040.getTotalHeap(); }

void br_min_heap_update(void)
{
    uint32_t f = br_free_heap();
    if (s_min_free_heap == 0 || f < s_min_free_heap) s_min_free_heap = f;
}
uint32_t br_min_free_heap(void) { return s_min_free_heap; }

/* Unified log_ring now backs both CDC and web Log.
 * br_serial_write/service are implemented in log_ring.c (single 64x128 line ring).
 * This stub provides the raw CDC write used by log_ring.c's br_serial_service. */
size_t br_serial_raw_write(const char *s, size_t len) {
    if (!len) return 0;
    return Serial.write((const uint8_t*)s, len);
}

void br_delay_ms(uint32_t ms) { delay(ms); }   /* yields: pumps TinyUSB */

/* Rising edge of the host's RTS line = "a terminal just opened the
 * port". Sampled every loop pass; 50 ms debounce. */
static bool s_rts_prev = false;
static uint32_t s_rts_since = 0;
static bool s_rts_stable_open = false;

bool br_rts_open_edge(void)
{
    uint8_t ls = tud_cdc_n_get_line_state(0);
    bool cur = (ls & 0x02) != 0;
    uint32_t now = millis();

    if (cur != s_rts_prev) {
        s_rts_prev = cur;
        s_rts_since = now;
        return false;
    }
    if (now - s_rts_since < 50) return false;   /* not stable yet */

    bool was_stable_open = s_rts_stable_open;
    s_rts_stable_open = cur;
    return cur && !was_stable_open;
}

static void cdc_write_all(const char *s, size_t len) {
    size_t off = 0;
    while (off < len) {
        uint32_t avail = tud_cdc_write_available();
        if (avail == 0) {
            tud_cdc_write_flush();
            br_delay_ms(1);
            continue;
        }
        size_t chunk = len - off;
        if (chunk > avail) chunk = avail;
        uint32_t n = tud_cdc_write(s + off, chunk);
        if (n == 0) {
            tud_cdc_write_flush();
            br_delay_ms(1);
            continue;
        }
        off += n;
        if (tud_cdc_write_available() == 0) tud_cdc_write_flush();
    }
    tud_cdc_write_flush();
}
static void cdc_write_str_all(const char *s) { if (s && *s) cdc_write_all(s, strlen(s)); }

void br_serial_webshell_poll(void) {
    static char line[256];
    static size_t pos = 0;
    static bool prompt_shown = false;
    static bool last_was_cr = false;
    /* process input regardless of DTR: write-only host probes must work */
    if (!prompt_shown) {
        cdc_write_str_all("\r\n> ");
        prompt_shown = true;
    }
    // Process at most 32 characters per poll to avoid starving the main loop
    for (int i = 0; i < 32 && tud_cdc_available(); i++) {
        int c = tud_cdc_read_char();
        if (c < 0) break;
        if (c == '\r' || c == '\n') {
            // CRLF coalesce: \r\n is one terminator
            if (c == '\n' && last_was_cr) { last_was_cr = false; continue; }
            last_was_cr = (c == '\r');
            cdc_write_str_all("\r\n");
            line[pos] = '\0';
            // trim leading whitespace and stray prompt chars
            char *p = line;
            while (*p == ' ' || *p == '\t' || *p == '>') p++;
            while (*p == ' ' || *p == '\t') p++;
            if (*p) {
                char out[SHELL_BUF_SIZE];
                webshell_run(p, out, sizeof(out));
                size_t n = strlen(out);
                if (n) cdc_write_all(out, n);
                if (n && out[n-1] != '\n') cdc_write_str_all("\r\n");
            } else if (pos != 0) {
                // non-empty but only whitespace/prompt — ignore
            }
            pos = 0;
            cdc_write_str_all("> ");
        } else if (c == 8 || c == 127) {
            if (pos) {
                pos--;
                cdc_write_str_all("\x08 \x08");
            }
            last_was_cr = false;
        } else if (c >= 32 && c < 127) {
            last_was_cr = false;
            if (pos < sizeof(line) - 1) {
                line[pos++] = (char)c;
                // echo with flow control
                char ch = (char)c;
                cdc_write_all(&ch, 1);
            }
        } else {
            last_was_cr = false;
        }
    }
}

void br_reboot(void)
{
    watchdog_reboot(0, 0, 0);
}

uint32_t br_cpu_hz(void) { return clock_get_hz(clk_sys); }

uint32_t br_peri_hz(void) { return clock_get_hz(clk_peri); }

uint32_t br_flash_freq_hz(void) {
    uint32_t sys = clock_get_hz(clk_sys);
#ifdef PICO_RP2350
    /* RP2350 QMI XIP runs at clk_sys; no SSI BAUDR to sample. */
    return sys;
#elif defined(XIP_SSI_BASE)
    uint32_t div = *(volatile uint32_t*)(XIP_SSI_BASE + SSI_BAUDR_OFFSET);
    if (div == 0 || (div & 1)) {
#ifdef PICO_FLASH_SPI_CLKDIV
        div = PICO_FLASH_SPI_CLKDIV;
#else
        div = 4;
#endif
    }
    return div ? sys / div : sys / 4;
#else
#ifdef PICO_FLASH_SPI_CLKDIV
    return sys / PICO_FLASH_SPI_CLKDIV;
#else
    return sys / 4;
#endif
#endif
}

uint16_t br_vreg_mv(void) {
    enum vreg_voltage v = vreg_get_voltage();
    if (v < VREG_VOLTAGE_0_85) v = VREG_VOLTAGE_0_85;
    if (v > VREG_VOLTAGE_1_30) v = VREG_VOLTAGE_1_30;
    return (uint16_t)(850 + ((int)v - (int)VREG_VOLTAGE_0_85) * 50);
}

bool br_cpu_set_mhz(uint32_t mhz) {
    if (mhz < 48 || mhz > 600) return false;
    return set_sys_clock_khz(mhz * 1000, true);
}

bool br_vreg_set_mv(uint16_t mv) {
    if (mv < 800 || mv > 1300) return false;
    // round to nearest 50mV, clamp to 850..1300 (10 steps)
    int idx = (int)(mv - 850 + 25) / 50;
    if (idx < 0) idx = 0;
    if (idx > 9) idx = 9;
    enum vreg_voltage v = (enum vreg_voltage)((int)VREG_VOLTAGE_0_85 + idx);
    vreg_set_voltage(v);
    return true;
}

uint16_t br_flash_mb(void)
{
#ifdef PICO_FLASH_SIZE_BYTES
    return (uint16_t)(PICO_FLASH_SIZE_BYTES / (1024UL * 1024UL));
#else
    return 2;
#endif
}

uint64_t br_flash_unique_id64(void)
{
    uint64_t id = 0;
    flash_get_unique_id((uint8_t *)&id);
    return id;
}

const char *br_core_version(void) { return ARDUINO_PICO_VERSION_STR; }

/* ------------------------------------------------------------------ */
/* Bridge: HTTP connection plumbing over CYW43 WiFiServer               */
/* One WiFiClient at a time; httpd.c serves one request per poll.       */
/* ------------------------------------------------------------------ */

#define HTTP_IDLE_TIMEOUT_MS 3000
#define HTTP_TX_TIMEOUT_MS   10000

volatile uint32_t g_http_wait_ms = 0;

/* per-boot dedup for http errors in this TU */
static char http_seen_main[4][32];
static uint8_t http_seen_main_n = 0;
static bool http_log_unique_main(const char *key) {
    for (uint8_t i = 0; i < http_seen_main_n; i++) if (!strcmp(http_seen_main[i], key)) return false;
    if (http_seen_main_n < 4) { strncpy(http_seen_main[http_seen_main_n], key, sizeof(http_seen_main[0])-1); http_seen_main[http_seen_main_n][sizeof(http_seen_main[0])-1]='\0'; http_seen_main_n++; }
    return true;
}

/* Per-connection HTTP I/O state for async operation — 1460B MSS */
static struct {
    char send_buf[1460];
    size_t send_pos;
    size_t send_len;
    uint32_t send_deadline;
    uint32_t recv_deadline;
    bool recv_deadline_set;
} s_http_io_state;

static void http_io_state_reset(void)
{
    s_http_io_state.send_len = 0;
    s_http_io_state.send_pos = 0;
    s_http_io_state.recv_deadline_set = false;
}

static int io_recv(char *buf, size_t maxlen, void *ud)
{
    (void)ud;
    if (!s_http_cli_active || !s_http_cli.connected()) return -1;
    uint32_t now = br_millis();
    if (!s_http_io_state.recv_deadline_set) {
        s_http_io_state.recv_deadline = now + HTTP_IDLE_TIMEOUT_MS;
        s_http_io_state.recv_deadline_set = true;
    }
    if (!s_http_cli.available()) {
        if (now >= s_http_io_state.recv_deadline) {
            s_http_io_state.recv_deadline_set = false;
            if (http_log_unique_main("idle timeout")) LOGW("http", "idle timeout");
            return 0;
        }
        return -2;  /* would block */
    }
    s_http_io_state.recv_deadline_set = false;
    int avail = s_http_cli.available();
    if (avail > (int)maxlen) avail = (int)maxlen;
    int got = s_http_cli.read((uint8_t*)buf, (size_t)avail);
    return got > 0 ? got : -1;
}

static size_t io_send(const char *buf, size_t len, void *ud)
{
    (void)ud;
    if (!s_http_cli_active) return 0;
    /* During an active body send skip connected() — it can block on the
     * CYW43 driver. The send deadline will close truly dead connections. */
    if (!http_send_active() && !s_http_cli.connected()) return 0;
    uint32_t now = br_millis();

    /* First, flush any buffered data */
    if (s_http_io_state.send_len > 0) {
        size_t remaining = s_http_io_state.send_len - s_http_io_state.send_pos;
        size_t w = s_http_cli.write((const uint8_t*)s_http_io_state.send_buf + s_http_io_state.send_pos, remaining);
        if (w == 0) {
            if (now - s_http_io_state.send_deadline > HTTP_TX_TIMEOUT_MS) {
                s_http_io_state.send_len = 0;
                if (http_log_unique_main("tx stall")) LOGW("http", "tx stall");
            }
            return 0;
        }
        s_http_io_state.send_pos += w;
        if (s_http_io_state.send_pos >= s_http_io_state.send_len) {
            s_http_io_state.send_len = 0;
        } else {
            return 0;
        }
    }

    /* Send at most ONE segment (≤1460 MSS) per call so each pass is fast.
     * Callers use s_send state to resume across passes. */
    if (len > 0) {
        size_t n = len > 1460 ? 1460 : len;
        size_t w = s_http_cli.write((const uint8_t*)buf, n);
        if (w == 0) {
            /* TCP buffer full — save for drain on next call */
            if (len <= sizeof(s_http_io_state.send_buf)) {
                memcpy(s_http_io_state.send_buf, buf, len);
                s_http_io_state.send_len = len;
                s_http_io_state.send_pos = 0;
                s_http_io_state.send_deadline = now;
            }
            return 0;
        }
        return w;
    }
    return 0;
}

static void io_stop(void *ud)
{
    (void)ud;
    if (s_http_cli_active) {
        /* Drain any buffered TX bytes before closing. */
        uint32_t t0 = br_millis();
        while (s_http_io_state.send_len > 0 && s_http_cli.connected()) {
            size_t remaining = s_http_io_state.send_len - s_http_io_state.send_pos;
            size_t w = s_http_cli.write(
                (const uint8_t*)s_http_io_state.send_buf + s_http_io_state.send_pos,
                remaining);
            if (w > 0) {
                s_http_io_state.send_pos += w;
                if (s_http_io_state.send_pos >= s_http_io_state.send_len)
                    s_http_io_state.send_len = 0;
            } else {
                break;
            }
            if (br_millis() - t0 > 2000) break;
            br_wdt_feed();
        }
        if (s_http_cli.connected()) s_http_cli.stop();
        s_http_cli_active = false;
    }
    http_io_state_reset();
    http_reset();
}

const struct http_io *br_http_io(void)
{
    static const struct http_io io = { io_recv, io_send, io_stop };
    return &io;
}

static uint32_t s_last_accept_ms = 0;
static bool s_listen_enabled = false;

bool br_http_poll(void)
{
    if (!s_wifi_inited || !s_listen_enabled) return false;
    if (!http_send_active() && !br_wifi_connected()) {
        if (s_http_cli_active) { s_http_cli.stop(); s_http_cli_active = false; http_reset(); }
        return false;
    }
    if (!s_srv_begun) {
        s_server.begin();
        s_srv_begun = true;
        s_last_accept_ms = millis();
    }
    if (s_http_cli_active && !http_send_active() && !s_http_cli.connected()) {
        s_http_cli.stop();
        s_http_cli_active = false;
        http_reset();
    }
    if (!s_http_cli_active) {
        WiFiClient c = s_server.accept();
        if (!c) return false;
        s_http_cli = c;
        s_http_cli_active = true;
        s_last_accept_ms = millis();
        return true;
    }
    s_last_accept_ms = millis();
    return s_http_cli_active;
}

void br_http_listen(void)
{
    s_listen_enabled = true;
}

void setup1() {}

void loop1()
{
    // single core mode: core1 idle, just feed watchdog
    br_wdt_feed();
    delay(1);
}

/* ------------------------------------------------------------------ */
/* Arduino entry points                                                */
/* ------------------------------------------------------------------ */

static void try_wifi_init(void);

void setup()
{
    /* FIRST ACTION: watchdog before anything else. A hang anywhere
     * (even here) must produce visible reset churn, not silence. */
    br_wdt_enable(15000);
    br_cs_init();
    log_ring_init();
    /* ensure early boot logs are visible even before config_load */
    s_cfg.web_log = true;
    s_cfg.serial_log = true;
    Serial.begin(115200);
    TinyUSBDevice.setProductDescriptor("RGB Keyboard");
    analogReadResolution(12);
    /* Diagnostics: which life are we on, and was the previous one cut by
     * the watchdog? Consecutive WDT lives = reset loop; count frozen at 1
     * while board stays up = no resets (points at USB link instead). */
    LOGI("boot", "life #%lu, prev life cut by WDT: %d",
         (unsigned long)br_boot_life(), br_prev_life_wdt() ? 1 : 0);
    br_mark_wdt_life();
    // verify SSI BAUDR is 4 (PICO_FLASH_SPI_CLKDIV=4) - ssi_baudr=4
    {
#ifdef XIP_SSI_BASE
        uint32_t div = *(volatile uint32_t*)(XIP_SSI_BASE + SSI_BAUDR_OFFSET);
        LOGI("boot", "SSI BAUDR=%lu (PICO_FLASH_SPI_CLKDIV=%d) flash_hz=%lu",
             (unsigned long)div, (int)PICO_FLASH_SPI_CLKDIV, (unsigned long)br_flash_freq_hz());
#endif
    }

    /* Native CYW43 WiFi (arduino-pico WiFi.h). No UART link to init. */
    try_wifi_init();
}

/* CYW43 init retry: a single failure at boot used to brick networking
 * for the whole run, so retry until the driver answers. */
static uint32_t s_wifi_init_next = 0;
static void try_wifi_init(void)
{
    s_wifi_init_next = millis() + 3000;

    if (WiFi.status() == WL_NO_MODULE) {
        LOGI("wifi", "CYW43 init FAILED (will retry)");
        s_wifi_inited = false;
        return;
    }
    s_wifi_inited = true;
    LOGI("wifi", "CYW43 init ok");
    br_wifi_status_invalidate();
    WiFi.mode(WIFI_STA);
    /* No driver auto-reconnect API: wifi_tick() re-joins every 5 s. */
}

void loop()
{
    if (!s_wifi_inited && (int32_t)(millis() - s_wifi_init_next) >= 0) {
        try_wifi_init();
    }
    usb_reenum_poll();
    wifi_tick(millis());
    app_poll();
    delay(1);
}
