/*
Copyright 2018 EEMBC / 2021 Protik – adapted for dash2
Apache 2.0
*/
#include "coremark.h"
#include "core_portme.h"
#include "../dash_api.h"
#include <stdarg.h>

#if VALIDATION_RUN
volatile ee_s32 seed1_volatile = 0x3415;
volatile ee_s32 seed2_volatile = 0x3415;
volatile ee_s32 seed3_volatile = 0x66;
#elif defined(PERFORMANCE_RUN)
volatile ee_s32 seed1_volatile = 0x0;
volatile ee_s32 seed2_volatile = 0x0;
volatile ee_s32 seed3_volatile = 0x66;
#elif defined(PROFILE_RUN)
volatile ee_s32 seed1_volatile = 0x8;
volatile ee_s32 seed2_volatile = 0x8;
volatile ee_s32 seed3_volatile = 0x8;
#else
volatile ee_s32 seed1_volatile = 0x0;
volatile ee_s32 seed2_volatile = 0x0;
volatile ee_s32 seed3_volatile = 0x66;
#endif
volatile ee_s32 seed4_volatile = 0;
volatile ee_s32 seed5_volatile = 0;

#define CLOCKS_PER_SEC 1000
#define EE_TICKS_PER_SEC CLOCKS_PER_SEC
static CORETIMETYPE start_time_val, stop_time_val;

CORETIMETYPE barebones_clock(void) {
    return (CORETIMETYPE)br_millis();
}
#define GETMYTIME(_t) (*_t = barebones_clock())
#define MYTIMEDIFF(fin, ini) ((fin) - (ini))

void start_time(void) { GETMYTIME(&start_time_val); }
void stop_time(void) { GETMYTIME(&stop_time_val); }
CORE_TICKS get_time(void) { return (CORE_TICKS)(MYTIMEDIFF(stop_time_val, start_time_val)); }
secs_ret time_in_secs(CORE_TICKS ticks) { return (secs_ret)ticks / (secs_ret)EE_TICKS_PER_SEC; }

ee_u32 default_num_contexts = 1;

int ee_printf(const char *fmt, ...) {
    char buf[256];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    if (n > 0) {
        // also log via dash
        // use LOGI via dash_vlog if available
        // fallback to printf for host build
        // send to log ring
        extern void dash_vlog(char level, const char *tag, const char *fmt, ...);
        // we already formatted, just use br_serial_write for terminal?
        br_serial_write(buf, n);
    }
    return n;
}

void portable_init(core_portable *p, int *argc, char *argv[]) {
    (void)argc; (void)argv;
    if (p) p->portable_id = 1;
}
void portable_fini(core_portable *p) {
    if (p) p->portable_id = 0;
}
