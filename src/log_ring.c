/* log_ring.c - unified ring for web Log tab and CDC serial.
 * Single source 128x128 static line ring.
 * -128 trim saves vs 256, deterministic, no malloc.
 * - CDC drains same ring non-destructively, web reads by seq.
 */
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <stdarg.h>

#include "dash_api.h"

#define LOG_RING_LINES 128
#define LOG_LINE_MAX   128
#define UNIFIED_MAX    128

typedef struct {
    uint32_t seq;
    uint8_t len;
    bool web_visible;
    char text[UNIFIED_MAX + 1];
} uni_slot_t;

static uni_slot_t s_uni[LOG_RING_LINES];
static volatile uint32_t s_uni_next = 1;      /* next seq to allocate */
static volatile uint32_t s_uni_cdc_tail = 1;  /* next seq CDC will send */

void log_ring_init(void) {
    memset(s_uni, 0, sizeof(s_uni));
    s_uni_next = 1;
    s_uni_cdc_tail = 1;
}

void log_ring_set(bool enable) {
    /* All logs are now always captured to the unified ring for both
     * CDC serial and web/dmesg. Serial is always on, esp stays separate.
     * Kept for API compat; no-op. */
    (void)enable;
}

int log_ring_count(void) {
    int n = 0;
    br_lock();
    for (int i = 0; i < LOG_RING_LINES; i++) if (s_uni[i].seq) n++;
    br_unlock();
    return n;
}

uint32_t log_ring_last_seq(void) {
    uint32_t v = s_uni_next;
    return v ? v - 1 : 0;
}

size_t log_ring_get(uint32_t want_seq, char *out, size_t out_size) {
    if (!out || out_size == 0) return 0;
    br_lock();
    for (int i = 0; i < LOG_RING_LINES; i++) {
        if (s_uni[i].seq == want_seq) {
            size_t n = s_uni[i].len < out_size - 1 ? s_uni[i].len : out_size - 1;
            memcpy(out, s_uni[i].text, n);
            out[n] = '\0';
            br_unlock();
            return n;
        }
    }
    br_unlock();
    return 0;
}

static void uni_append(const char *line, size_t len) {
    if (!line || len == 0) return;
    if (len > UNIFIED_MAX) len = UNIFIED_MAX;
    br_lock();
    uint32_t seq = s_uni_next++;
    uint32_t idx = (seq - 1) % LOG_RING_LINES;
    s_uni[idx].seq = seq;
    s_uni[idx].len = (uint8_t)len;
    s_uni[idx].web_visible = true;
    memcpy(s_uni[idx].text, line, len);
    s_uni[idx].text[len] = '\0';
    /* if CDC tail was overwritten (ring wrapped before CDC drained),
     * advance it to oldest still retained */
    uint32_t oldest = seq >= LOG_RING_LINES ? seq - LOG_RING_LINES + 1 : 1;
    if (s_uni_cdc_tail < oldest) s_uni_cdc_tail = oldest;
    br_unlock();
}

/* br_serial_write/service are the CDC byte-stream API but now backed
 * by the same line ring (line granularity). */
void br_serial_write(const char *s, size_t len) {
    if (!s || len == 0) return;
    /* dash_vlog always provides a single \n-terminated line; if caller
     * provides multiple lines, split */
    size_t start = 0;
    for (size_t i = 0; i < len; i++) {
        if (s[i] == '\n') {
            size_t l = i - start + 1;
            if (l) uni_append(s + start, l);
            start = i + 1;
        }
    }
    if (start < len) {
        uni_append(s + start, len - start);
    }
}

void br_serial_service(void) {
    br_lock();
    uint32_t tail = s_uni_cdc_tail;
    uint32_t head = s_uni_next;
    if (tail >= head) { br_unlock(); return; }
    br_unlock();

    /* batch up to 256 bytes outside lock, like before */
    char buf[256];
    size_t n = 0;
    uint32_t cur = tail;
    while (cur < head && n < sizeof(buf)) {
        char tmp[UNIFIED_MAX + 1];
        size_t got = 0;
        br_lock();
        uint32_t idx = (cur - 1) % LOG_RING_LINES;
        if (s_uni[idx].seq == cur) {
            got = s_uni[idx].len;
            if (got > sizeof(tmp) - 1) got = sizeof(tmp) - 1;
            if (n + got > sizeof(buf)) got = 0; /* would overflow batch */
            else memcpy(tmp, s_uni[idx].text, got);
        } else {
            /* overwritten before CDC could send -> skip */
            got = 0;
        }
        br_unlock();
        if (got == 0) {
            if (s_uni[idx].seq != cur) cur++; /* skip missing */
            else break;
            continue;
        }
        memcpy(buf + n, tmp, got);
        n += got;
        cur++;
        /* coalesce up to 3-4 lines per batch, but don't cross too much */
        if (n + 32 > sizeof(buf)) break;
    }
    if (n == 0) {
        /* advance tail past missing entries */
        br_lock();
        if (cur != tail) s_uni_cdc_tail = cur;
        br_unlock();
        return;
    }
    /* outside any lock: may block on CDC flow control.
     * Write UNCONDITIONALLY: when no terminal is attached the core
     * discards/buffers cheaply, and gating here silently hid every
     * diagnostic from O_RDONLY captures (no DTR). */
    extern size_t br_serial_raw_write(const char *s, size_t len);
    size_t written = br_serial_raw_write(buf, n);
    br_lock();
    if (written >= n) {
        s_uni_cdc_tail = cur;
    } else if (written > 0) {
        /* partial write: advance tail by lines that fit in written bytes */
        size_t sent = 0;
        uint32_t new_tail = tail;
        while (new_tail < cur && sent < written) {
            uint32_t idx = (new_tail - 1) % LOG_RING_LINES;
            if (s_uni[idx].seq == new_tail) {
                if (sent + s_uni[idx].len <= written) {
                    sent += s_uni[idx].len;
                    new_tail++;
                } else {
                    break; /* line doesn't fully fit */
                }
            } else {
                new_tail++; /* skip missing */
            }
        }
        s_uni_cdc_tail = new_tail;
    }
    br_unlock();
}

void dash_vlog(char level, const char *tag, const char *fmt, ...)
{
    char msg[LOG_LINE_MAX];
    char full[LOG_LINE_MAX + 48];

    va_list ap;
    va_start(ap, fmt);
    vsnprintf(msg, sizeof(msg), fmt, ap);
    va_end(ap);

    size_t ml = strlen(msg);
    while (ml && (msg[ml - 1] == '\n' || msg[ml - 1] == '\r')) ml--;
    msg[ml] = '\0';

    uint32_t up_s = br_millis() / 1000u;
    int n = snprintf(full, sizeof(full), "%c (%lu) %s: %s",
                     level, (unsigned long)up_s, tag, msg);
    if (n < 0) return;
    if (n >= (int)sizeof(full)) n = (int)sizeof(full) - 1;
    full[n++] = '\n';

    uni_append(full, (size_t)n);
}
