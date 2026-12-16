/* gpio_ctl.c - pin modes, PWM slices, ADC reads.
 * Ported from c3dash gpio_apply_mode()/adc_* with LEDC replaced by RP2040
 * hardware PWM (via the br_pwm_* bridges in main.cpp).
 *
 * Note: on RP2040 two adjacent pins share one PWM slice, so pins paired on
 * the same slice share a frequency; reconfiguring one reconfigures both.
 */
#include <stdio.h>
#include <string.h>

#include "dash_api.h"

static const char *TAG = "gpio";

#define MAX_PIN 30

static int s_gpio_mode[MAX_PIN];
static bool s_gpio_is_output[MAX_PIN];
static int s_gpio_out_level[MAX_PIN];

int s_gpio_pwm_duty[30];
int s_gpio_pwm_freq[30];

const char *gpio_mode_str(int mode)
{
    switch (mode) {
    case DASH_GPIO_MODE_OUT_LO: return "output_lo";
    case DASH_GPIO_MODE_OUT_HI: return "output_hi";
    case DASH_GPIO_MODE_PWM:    return "pwm";
    case DASH_GPIO_MODE_ADC:    return "adc";
    default:                    return "input";
    }
}

int gpio_get_mode(int pin)
{
    if (!dash_pin_valid(pin)) return DASH_GPIO_MODE_INPUT;
    return s_gpio_mode[pin];
}

void gpio_set_mode_state(int pin, int mode)
{
    if (!dash_pin_valid(pin)) return;
    s_gpio_mode[pin] = mode;
}

bool gpio_is_output(int pin) { return dash_pin_valid(pin) && s_gpio_is_output[pin]; }

int gpio_read_level(int pin)
{
    if (!dash_pin_valid(pin)) return 0;
    return br_gpio_read(pin);
}

void gpio_init_all(void)
{
    /* inputs with pullups would skew ADC readings; plain inputs by default.
     * pinMode is applied lazily per-pin so we only touch exposed pins. */
}

static void stop_pwm_if_running(int pin)
{
    br_pwm_stop(pin);
}

/* ------------------------------------------------------------------ */
/* ADC                                                                 */
/* ------------------------------------------------------------------ */

int gpio_adc_raw(int pin)
{
    if (!dash_pin_valid(pin)) return -1;
    if (!s_dash_pins[dash_pin_index(pin)].adc) return -1;
    return br_adc_read(pin);
}

/* ------------------------------------------------------------------ */
/* Mode application                                                    */
/* ------------------------------------------------------------------ */

void gpio_apply_mode(int pin, int mode, int duty, int freq)
{
    if (!dash_pin_valid(pin)) return;

    stop_pwm_if_running(pin);

    s_gpio_mode[pin] = mode;
    s_gpio_pwm_duty[pin] = duty;
    if (freq <= 0) freq = 1000;
    s_gpio_pwm_freq[pin] = freq;

    switch (mode) {
    case DASH_GPIO_MODE_OUT_LO:
    case DASH_GPIO_MODE_OUT_HI: {
        int hi = mode == DASH_GPIO_MODE_OUT_HI;
        s_gpio_is_output[pin] = true;
        s_gpio_out_level[pin] = hi;
        br_gpio_output(pin, hi);
        LOGI(TAG, "GPIO%d -> %d", pin, hi);
        break;
    }

    case DASH_GPIO_MODE_PWM:
        s_gpio_is_output[pin] = true;
        if (!br_pwm_start(pin, freq, duty)) {
            LOGW(TAG, "GPIO%d PWM start failed", pin);
            s_gpio_is_output[pin] = false;
            br_gpio_input(pin, true);
        } else {
            LOGI(TAG, "GPIO%d PWM %d%% %dHz", pin, duty, freq);
        }
        break;

    case DASH_GPIO_MODE_ADC:
    case DASH_GPIO_MODE_INPUT:
    default:
        s_gpio_is_output[pin] = false;
        br_gpio_input(pin, true);
        break;
    }
}
