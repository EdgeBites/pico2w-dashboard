/* ------------------------------------------------------------------ */
/* hid_task.c – USB HID keyboard execution engine                      */
/*                                                                      */
/* Drives sequential and periodic profile playback via Adafruit USBD_HID*/
/* Called from app_poll() each pass (~1 ms cadence).                     */
/* ------------------------------------------------------------------ */

#include "dash_api.h"
#include <string.h>
#include <stdlib.h>

/* bridge functions implemented in main.cpp */
extern void     br_hid_send(uint8_t keycode);
extern void     br_hid_release(void);
extern bool     br_hid_ready(void);

/* xorshift32 PRNG for random delay jitter */
static uint32_t s_rnd_state = 12345;
static uint32_t rnd_next(void)
{
    uint32_t x = s_rnd_state;
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    s_rnd_state = x ? x : 1;
    return x;
}

static uint32_t rnd_delay_ms(uint32_t base_ms, uint8_t pct)
{
    if (!pct || !base_ms) return base_ms;
    uint32_t range = base_ms * (uint32_t)pct / 100;
    if (!range) return base_ms;
    return base_ms + (rnd_next() % (range + 1));
}

/* ------------------------------------------------------------------ */
/* Sequential profile state machine                                    */
/* ------------------------------------------------------------------ */

typedef enum {
    SEQ_IDLE,
    SEQ_SEND,
    SEQ_PRESS,
    SEQ_WAIT,
} seq_state_t;

static seq_state_t s_seq_state = SEQ_IDLE;
static int         s_seq_key_idx;
static uint32_t    s_seq_next_ms;

static void seq_start(int profile)
{
    s_seq_key_idx = 0;
    s_seq_state   = SEQ_SEND;
    (void)profile;
}

static void seq_stop(void)
{
    br_hid_release();
    s_seq_state = SEQ_IDLE;
}

static void seq_tick(uint32_t now)
{
    if (s_seq_state == SEQ_IDLE) return;
    if (!br_hid_ready()) return;

    const hid_profile_t *p = &s_cfg.hid_profiles[s_cfg.hid_active];
    int count = p->count;
    if (count <= 0 || count > CFG_HID_MAX_KEYS) { seq_stop(); return; }

    switch (s_seq_state) {

    case SEQ_SEND: {
        uint8_t key = p->key[s_seq_key_idx];
        if (key) br_hid_send(key);
        s_seq_next_ms = now + rnd_delay_ms(s_cfg.hid_pressed_ms, s_cfg.hid_seq_rnd_pct);
        s_seq_state = SEQ_PRESS;
        break;
    }

    case SEQ_PRESS:
        if ((int32_t)(now - s_seq_next_ms) >= 0) {
            br_hid_release();
            s_seq_next_ms = now + rnd_delay_ms(p->delay_ms[s_seq_key_idx], s_cfg.hid_seq_rnd_pct);
            s_seq_state = SEQ_WAIT;
        }
        break;

    case SEQ_WAIT:
        if ((int32_t)(now - s_seq_next_ms) >= 0) {
            s_seq_key_idx++;
            if (s_seq_key_idx >= count) {
                s_seq_key_idx = 0;     /* loop profile */
            }
            s_seq_state = SEQ_SEND;
        }
        break;

    default:
        seq_stop();
        break;
    }
}

/* ------------------------------------------------------------------ */
/* Periodic profile state machine                                      */
/*                                                                      */
/* Each key in the active periodic profile fires independently at its   */
/* own configured interval.  A short 50 ms hold ensures the host sees   */
/* the key press.                                                      */
/* ------------------------------------------------------------------ */

#define PER_HOLD_MS 50

static uint32_t s_per_next[CFG_HID_MAX_KEYS];   /* next fire time   */
static uint32_t s_per_release[CFG_HID_MAX_KEYS]; /* release timer   */
static uint8_t  s_per_held[CFG_HID_MAX_KEYS];    /* 1 = key held    */

static void per_reset(void)
{
    memset(s_per_next,    0, sizeof(s_per_next));
    memset(s_per_release, 0, sizeof(s_per_release));
    memset(s_per_held,    0, sizeof(s_per_held));
}

static void per_tick(uint32_t now)
{
    if (!s_cfg.hid_periodic) return;
    int pi = s_cfg.hid_periodic_active;
    if (pi < 0 || pi >= s_cfg.hid_periodic_count) return;
    if (!br_hid_ready()) return;

    const hid_periodic_profile_t *p = &s_cfg.hid_periodic_profiles[pi];
    int count = p->count;
    if (count <= 0 || count > CFG_HID_MAX_KEYS) return;

    /* schedule first fires on profile entry */
    static int s_last_pi = -1;
    if (pi != s_last_pi) {
        per_reset();
        for (int k = 0; k < count; k++) {
            if (p->key[k] && p->period_ms[k])
                s_per_next[k] = now;   /* fire immediately on entry */
        }
        s_last_pi = pi;
    }

    for (int k = 0; k < count; k++) {
        uint8_t key = p->key[k];
        if (!key || !p->period_ms[k]) continue;

        /* release phase */
        if (s_per_held[k] && (int32_t)(now - s_per_release[k]) >= 0) {
            br_hid_release();
            s_per_held[k] = 0;
            s_per_next[k] = now + rnd_delay_ms(p->period_ms[k], s_cfg.hid_per_rnd_pct);
        }

        /* fire phase */
        if (!s_per_held[k] && (int32_t)(now - s_per_next[k]) >= 0) {
            br_hid_send(key);
            s_per_held[k]    = 1;
            s_per_release[k] = now + s_cfg.hid_pressed_ms;
        }
    }
}

static void per_stop(void)
{
    br_hid_release();
    per_reset();
}

/* ------------------------------------------------------------------ */
/* Public API                                                          */
/* ------------------------------------------------------------------ */

void hid_tick(uint32_t now)
{
    if (!s_cfg.usb_hid) return;

    /* --- sequential --- */
    static int8_t s_last_seq_active = -1;
    if (s_cfg.hid_running && s_cfg.hid_active >= 0 && s_cfg.hid_active < s_cfg.hid_count) {
        if (s_cfg.hid_active != s_last_seq_active) {
            seq_stop();
            seq_start(s_cfg.hid_active);
            s_last_seq_active = s_cfg.hid_active;
        }
        seq_tick(now);
    } else {
        if (s_last_seq_active != -1) {
            seq_stop();
            s_last_seq_active = -1;
        }
    }

    /* --- periodic --- */
    static int8_t s_last_per_active = -1;
    if (s_cfg.hid_periodic && s_cfg.hid_periodic_active >= 0 &&
        s_cfg.hid_periodic_active < s_cfg.hid_periodic_count) {
        if (s_cfg.hid_periodic_active != s_last_per_active) {
            per_stop();
            s_last_per_active = s_cfg.hid_periodic_active;
        }
        per_tick(now);
    } else {
        if (s_last_per_active != -1) {
            per_stop();
            s_last_per_active = -1;
        }
    }
}
