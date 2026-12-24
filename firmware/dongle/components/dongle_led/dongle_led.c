#include "dongle_led.h"
#include <stdatomic.h>
#include "driver/ledc.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "sdkconfig.h"

#define TICK_MS     50
#define CHANNEL     LEDC_CHANNEL_0
#define TIMER       LEDC_TIMER_0

static const char *TAG = "led";
static _Atomic int s_state = LED_START;
static _Atomic uint32_t s_levels;           // steady | blink << 8
static _Atomic int s_show = -1;             // state shown instead ...
static _Atomic int s_show_ticks;            // ... for this many ticks

#if CONFIG_DONGLE_LED_GPIO >= 0
static esp_timer_handle_t s_timer;

static void on_tick(void *arg)
{
    static int shown = -1, last = -1;
    static uint32_t t_ms;
    int st = atomic_load(&s_state);
    if (atomic_load(&s_show_ticks) > 0) {
        atomic_fetch_sub(&s_show_ticks, 1);
        st = atomic_load(&s_show);
    }
    t_ms = st == last ? t_ms + TICK_MS : 0;
    last = st;
    const int level = (int)led_level(st, t_ms, dongle_led_get_levels());
    if (level == shown) return;
    shown = level;
    ledc_set_duty(LEDC_LOW_SPEED_MODE, CHANNEL, (uint32_t)level * 1023 / 100);
    ledc_update_duty(LEDC_LOW_SPEED_MODE, CHANNEL);
}

esp_err_t dongle_led_start(void)
{
    dongle_led_set_levels(LED_LEVELS_DEFAULT);
    const ledc_timer_config_t t = {.speed_mode = LEDC_LOW_SPEED_MODE, .duty_resolution = LEDC_TIMER_10_BIT,
                                   .timer_num = TIMER, .freq_hz = 5000, .clk_cfg = LEDC_AUTO_CLK};
    const ledc_channel_config_t c = {.gpio_num = CONFIG_DONGLE_LED_GPIO, .speed_mode = LEDC_LOW_SPEED_MODE,
                                     .channel = CHANNEL, .timer_sel = TIMER, .duty = 0,
#if CONFIG_DONGLE_LED_ACTIVE_LOW
                                     .flags.output_invert = 1,
#endif
    };
    const esp_timer_create_args_t a = {.callback = on_tick, .name = "led", .skip_unhandled_events = true};
    esp_err_t err = ledc_timer_config(&t);
    if (err == ESP_OK) err = ledc_channel_config(&c);
    if (err == ESP_OK) err = esp_timer_create(&a, &s_timer);
    if (err == ESP_OK) err = esp_timer_start_periodic(s_timer, TICK_MS * 1000);
    if (err != ESP_OK) ESP_LOGE(TAG, "no status LED: %s", esp_err_to_name(err));
    return err;
}
#else
esp_err_t dongle_led_start(void)
{
    return ESP_OK;
}
#endif

void dongle_led_update(const led_input_t *in)
{
    const int st = led_pick(in), old = atomic_exchange(&s_state, st);
    if (st != old) ESP_LOGI(TAG, "LED %s", led_state_name(st));
}

void dongle_led_set_levels(led_levels_t lv)
{
    atomic_store(&s_levels, lv.steady | (uint32_t)lv.blink << 8);
}

led_levels_t dongle_led_get_levels(void)
{
    const uint32_t v = atomic_load(&s_levels);
    return (led_levels_t){.steady = (uint8_t)v, .blink = (uint8_t)(v >> 8)};
}

void dongle_led_show(led_state_t st, uint32_t seconds)
{
    atomic_store(&s_show, (int)st);
    atomic_store(&s_show_ticks, (int)(seconds * 1000 / TICK_MS));
}

led_state_t dongle_led_state(void)
{
    return atomic_load(&s_state);
}
