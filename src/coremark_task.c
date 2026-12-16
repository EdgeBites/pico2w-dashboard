/* coremark_task.c - EEMBC CoreMark non-blocking wrapper for dash2.
 * Uses vendored EEMBC sources in src/coremark/ (core_list_join.c,
 * core_matrix.c, core_state.c, core_util.c) with dash_api bridges.
 * Runs in slices per app_poll(). Score = iterations*1000/elapsed_ms.
 */
#include <string.h>
#include <stdio.h>
#include "dash_api.h"
#include "coremark/coremark.h"
extern ee_s32 get_seed_32(int i);
extern volatile ee_s32 seed1_volatile, seed2_volatile, seed3_volatile, seed4_volatile, seed5_volatile;

static bool s_busy = false;
static bool s_done = false;
static uint32_t s_iter_total = 0;
static uint32_t s_iter_cur = 0;
static uint32_t s_t0_ms = 0;
static float s_score = 0.0f;
static int s_pr = 0;
static float s_mhz = 0.0f;
static char s_out[96] = "";

#define TARGET_MS_DEFAULT   1000
#define TARGET_MS_MIN       1000
#define CALIB_ITER          20
#define SLICE_COUNT         50
#define WDT_FEED_EVERY      3200

static uint32_t s_target_ms = TARGET_MS_DEFAULT;
static uint32_t s_calibrated_iter = 0;

static float calc_score(uint32_t iter, uint32_t elapsed_ms) {
    if (elapsed_ms == 0) elapsed_ms = 1;
    return (float)iter * 1000.0f / (float)elapsed_ms;
}

/* EEMBC state */
static ee_u8 s_memblock[TOTAL_DATA_SIZE];
static core_results s_res;
static bool s_eembc_inited = false;

static void eembc_init(uint32_t iterations) {
    // seeds - use volatile seeds + iterations for entropy
    extern volatile ee_s32 seed1_volatile, seed2_volatile, seed3_volatile, seed4_volatile;
    seed4_volatile = (ee_s32)iterations;
    s_res.seed1 = (ee_s16)get_seed_32(1);
    s_res.seed2 = (ee_s16)get_seed_32(2);
    s_res.seed3 = (ee_s16)get_seed_32(3);
    s_res.iterations = iterations;
    s_res.execs = ALL_ALGORITHMS_MASK;
    s_res.memblock[0] = s_memblock;
    s_res.size = TOTAL_DATA_SIZE;
    s_res.err = 0;
    s_res.crc = 0;
    s_res.crclist = 0;
    s_res.crcmatrix = 0;
    s_res.crcstate = 0;

    // partition memblock like eembc main()
    ee_u16 num_algorithms = 0;
    for (ee_u16 i = 0; i < NUM_ALGORITHMS; i++) {
        if ((1 << (ee_u32)i) & s_res.execs) num_algorithms++;
    }
    // size per algorithm
    for (ee_u16 i = 0; i < 1; i++) { // only one context
        s_res.size = TOTAL_DATA_SIZE / num_algorithms;
    }
    ee_u16 j = 0;
    for (ee_u16 i = 0; i < NUM_ALGORITHMS; i++) {
        if ((1 << (ee_u32)i) & s_res.execs) {
            s_res.memblock[j+1] = (char *)s_res.memblock[0] + s_res.size * j;
            j++;
        }
    }
    // init algorithms
    if (s_res.execs & ID_LIST) {
        s_res.list = core_list_init(s_res.size, (list_head *)s_res.memblock[1], s_res.seed1);
    }
    if (s_res.execs & ID_MATRIX) {
        core_init_matrix(s_res.size, s_res.memblock[2], (ee_s32)s_res.seed1 | (((ee_s32)s_res.seed2) << 16), &s_res.mat);
    }
    if (s_res.execs & ID_STATE) {
        core_init_state(s_res.size, s_res.seed1, (ee_u8 *)s_res.memblock[3]);
    }
    s_eembc_inited = true;
}

static void coremark_do_slice(uint32_t n) {
    // pure EEMBC iteration body – no synthetic scaling
    for (uint32_t i = 0; i < n; i++) {
        ee_u16 crc = core_bench_list(&s_res, 1);
        s_res.crc = crcu16(crc, s_res.crc);
        crc = core_bench_list(&s_res, -1);
        s_res.crc = crcu16(crc, s_res.crc);
        if (s_iter_cur + i == 0) {
            s_res.crclist = s_res.crc;
        }
        if ((i % WDT_FEED_EVERY) == 0) br_wdt_feed();
        // list sort internally calls calc_func which exercises matrix/state
    }
}

static void run_calibration(void) {
    // trial run to estimate iterations for TARGET_MS
    uint32_t trial = CALIB_ITER;
    eembc_init(trial);
    s_res.crc = 0; s_res.crclist = 0;
    uint32_t t0 = br_millis();
    coremark_do_slice(trial);
    uint32_t elapsed = br_millis() - t0;
    if (elapsed == 0) elapsed = 1;
    s_calibrated_iter = (trial * s_target_ms) / elapsed;
    if (s_calibrated_iter < 10) s_calibrated_iter = 10;
    if (s_calibrated_iter > 20000) s_calibrated_iter = 20000;
    // re-init for real run later
    s_eembc_inited = false;
}

bool coremark_is_running(void) { return s_busy; }
bool coremark_is_done(void) { return s_done; }
float coremark_score(void) { return s_score; }
int coremark_pr(void) { return s_pr; }
float coremark_mhz(void) { return s_mhz; }
uint32_t coremark_iter(void) { return s_iter_total; }
const char *coremark_out(void) { return s_out; }

bool coremark_start(uint32_t iter) {
    if (s_busy) return false;

    if (iter == 0) {
        run_calibration();
    } else {
        if (iter < 10) iter = 10;
        if (iter > 20000) iter = 20000;
        s_calibrated_iter = iter;
    }

    s_iter_total = s_calibrated_iter;
    s_iter_cur = 0;
    s_t0_ms = br_millis();
    s_busy = true;
    s_done = false;
    s_score = 0;
    s_pr = 0;
    s_mhz = 0;
    s_out[0] = '\0';

    eembc_init(s_calibrated_iter);
    s_res.crc = 0; s_res.crclist = 0;
    // first slice will capture crclist correctly via coremark_do_slice

    LOGI("coremark", "start %lu iter (target %lums) size=%lu", (unsigned long)s_calibrated_iter, (unsigned long)s_target_ms, (unsigned long)s_res.size);
    return true;
}

void coremark_poll(uint32_t now_ms) {
    (void)now_ms;
    if (!s_busy) return;

    uint32_t slice = s_calibrated_iter / SLICE_COUNT;
    if (slice == 0) slice = 1;
    if (s_iter_cur + slice > s_calibrated_iter) slice = s_calibrated_iter - s_iter_cur;

    if (slice == 0) {
        uint32_t elapsed = br_millis() - s_t0_ms;
        s_score = calc_score(s_calibrated_iter, elapsed);
        s_pr = (int)(s_score / 2.3f + 0.5f);
        float mhz = (float)br_cpu_hz() / 1e6f;
        if (mhz < 1) mhz = 1;
        s_mhz = s_score / mhz;
        snprintf(s_out, sizeof(s_out), "CoreMark: %.1f, PR%d, %.2f/MHz", (double)s_score, s_pr, (double)s_mhz);
        s_busy = false;
        s_done = true;
        LOGI("coremark", "%s iter=%lu elapsed=%lums crc=%04x", s_out, (unsigned long)s_calibrated_iter, (unsigned long)elapsed, s_res.crc);
        return;
    }

    coremark_do_slice(slice);
    s_iter_cur += slice;

    if (s_iter_cur >= s_calibrated_iter) {
        uint32_t elapsed = br_millis() - s_t0_ms;
        s_score = calc_score(s_calibrated_iter, elapsed);
        s_pr = (int)(s_score / 2.3f + 0.5f);
        float mhz = (float)br_cpu_hz() / 1e6f;
        if (mhz < 1) mhz = 1;
        s_mhz = s_score / mhz;
        snprintf(s_out, sizeof(s_out), "CoreMark: %.1f, PR%d, %.2f/MHz", (double)s_score, s_pr, (double)s_mhz);
        s_busy = false;
        s_done = true;
        LOGI("coremark", "%s iter=%lu elapsed=%lums crc=%04x", s_out, (unsigned long)s_calibrated_iter, (unsigned long)elapsed, s_res.crc);
    }
}

void coremark_set_target_ms(uint32_t ms) {
    s_target_ms = (ms < TARGET_MS_MIN) ? TARGET_MS_MIN : ms;
}

uint32_t coremark_target_ms(void) {
    return s_target_ms;
}
