#include "driver/gpio.h"
#include "driver/ledc.h"
#include "driver/pulse_cnt.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#define BUTTON_GPIO GPIO_NUM_21

#define ENC_DT_GPIO GPIO_NUM_1
#define ENC_CLK_GPIO GPIO_NUM_2

#define DC_GPIO GPIO_NUM_8

#define BUTTON_DEBOUNCE_US 20000

#define ENC_PCNT_HIGH_LIMIT 1000
#define ENC_PCNT_LOW_LIMIT -1000
#define ENC_GLITCH_NS 10000
#define ENC_COUNTS_PER_REV 80

#define TARGET_ANGLE_STEP_DEG 90
#define TARGET_ANGLE_MAX_DEG 180

#define PWM_FREQUENCY_HZ 20000
#define PWM_RESOLUTION LEDC_TIMER_10_BIT
#define PWM_PERIOD_OFFSET 0
#define PWM_MIN_DUTY 0
#define PWM_MAX_DUTY ((1U << PWM_RESOLUTION) - 1)
#define PWM_START_DUTY PWM_MIN_DUTY
#define PWM_SPEED_MODE LEDC_LOW_SPEED_MODE
#define PWM_CHANNEL LEDC_CHANNEL_0
#define PWM_TIMER LEDC_TIMER_0
#define PWM_CLOCK_SOURCE LEDC_AUTO_CLK
#define PWM_STOP_DUTY 220
#define PWM_RUN_MAX_DUTY 500

#define SUPERLOOP_DELAY 10

#define PID_KP 14
#define PID_KI 100
#define PID_KD 0.25f
#define PID_DT (SUPERLOOP_DELAY / 1000.0f)
#define KI_MAX_VALUE (250.0f / PID_KI)
#define KI_ZONE_COUNT 2
#define KD_MIN_VALUE -30

static const char *TAG = "MAIN";

static uint8_t button_prev_read = 1;
static uint8_t button_stable_state = 1;
static int64_t button_last_changed_us = 0;
static int16_t target_deg = 0;
static int target_count = 0;

static pcnt_unit_handle_t enc_handle = NULL;
static int enc_count = 0;

static int error_count = 0;
static float integral = 0.0f;
static int prev_error_count = 0;

static uint16_t pwm_dc_duty = 0;

static void button_init(void) {
    gpio_config_t config = {
        .pin_bit_mask = 1ULL << BUTTON_GPIO,
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    ESP_ERROR_CHECK(gpio_config(&config));

    button_prev_read = gpio_get_level(BUTTON_GPIO);
    button_stable_state = button_prev_read;
    button_last_changed_us = esp_timer_get_time();

    ESP_LOGI(TAG, "BUTTON init successful - GPIO: %d", BUTTON_GPIO);
}

static void encoder_init(void) {
    pcnt_unit_config_t unit_config = {
        .high_limit = ENC_PCNT_HIGH_LIMIT,
        .low_limit = ENC_PCNT_LOW_LIMIT,
        .flags.accum_count = true,
    };
    ESP_ERROR_CHECK(pcnt_new_unit(&unit_config, &enc_handle));

    pcnt_glitch_filter_config_t filter_config = {
        .max_glitch_ns = ENC_GLITCH_NS,
    };
    ESP_ERROR_CHECK(pcnt_unit_set_glitch_filter(enc_handle, &filter_config));

    pcnt_chan_config_t chan_a_config = {
        .edge_gpio_num = ENC_CLK_GPIO,
        .level_gpio_num = ENC_DT_GPIO,
    };
    pcnt_channel_handle_t chan_a = NULL;
    ESP_ERROR_CHECK(pcnt_new_channel(enc_handle, &chan_a_config, &chan_a));

    pcnt_chan_config_t chan_b_config = {
        .edge_gpio_num = ENC_DT_GPIO,
        .level_gpio_num = ENC_CLK_GPIO,
    };
    pcnt_channel_handle_t chan_b = NULL;
    ESP_ERROR_CHECK(pcnt_new_channel(enc_handle, &chan_b_config, &chan_b));

    ESP_ERROR_CHECK(pcnt_channel_set_edge_action(chan_a, PCNT_CHANNEL_EDGE_ACTION_DECREASE, PCNT_CHANNEL_EDGE_ACTION_INCREASE));
    ESP_ERROR_CHECK(pcnt_channel_set_level_action(chan_a, PCNT_CHANNEL_LEVEL_ACTION_KEEP, PCNT_CHANNEL_LEVEL_ACTION_INVERSE));
    ESP_ERROR_CHECK(pcnt_channel_set_edge_action(chan_b, PCNT_CHANNEL_EDGE_ACTION_INCREASE, PCNT_CHANNEL_EDGE_ACTION_DECREASE));
    ESP_ERROR_CHECK(pcnt_channel_set_level_action(chan_b, PCNT_CHANNEL_LEVEL_ACTION_KEEP, PCNT_CHANNEL_LEVEL_ACTION_INVERSE));

    ESP_ERROR_CHECK(pcnt_unit_add_watch_point(enc_handle, ENC_PCNT_HIGH_LIMIT));
    ESP_ERROR_CHECK(pcnt_unit_add_watch_point(enc_handle, ENC_PCNT_LOW_LIMIT));

    ESP_ERROR_CHECK(pcnt_unit_enable(enc_handle));
    ESP_ERROR_CHECK(pcnt_unit_clear_count(enc_handle));
    ESP_ERROR_CHECK(pcnt_unit_start(enc_handle));

    ESP_LOGI(TAG, "ENCODER (PCNT) init successful - GPIO DT: %d | GPIO CLK: %d", ENC_DT_GPIO, ENC_CLK_GPIO);
}

static void pwm_init(void) {
    ledc_timer_config_t timer_config = {
        .speed_mode = PWM_SPEED_MODE,
        .timer_num = PWM_TIMER,
        .duty_resolution = PWM_RESOLUTION,
        .freq_hz = PWM_FREQUENCY_HZ,
        .clk_cfg = PWM_CLOCK_SOURCE,
    };
    ESP_ERROR_CHECK(ledc_timer_config(&timer_config));

    ledc_channel_config_t channel_config = {
        .gpio_num = DC_GPIO,
        .speed_mode = PWM_SPEED_MODE,
        .channel = PWM_CHANNEL,
        .timer_sel = PWM_TIMER,
        .duty = PWM_START_DUTY,
        .hpoint = PWM_PERIOD_OFFSET,
    };
    ESP_ERROR_CHECK(ledc_channel_config(&channel_config));
}

static void pwm_set_duty(uint16_t duty) {
    if (duty > PWM_MAX_DUTY)
        duty = PWM_MAX_DUTY;

    esp_err_t set_error = ledc_set_duty(PWM_SPEED_MODE, PWM_CHANNEL, duty);
    if (set_error != ESP_OK) {
        ESP_LOGE(TAG, "Set duty error: %s", esp_err_to_name(set_error));
    }

    esp_err_t update_error = ledc_update_duty(PWM_SPEED_MODE, PWM_CHANNEL);
    if (update_error != ESP_OK) {
        ESP_LOGE(TAG, "Update duty error: %s", esp_err_to_name(update_error));
    }
}

static void change_target_angle(void) {
    target_deg += TARGET_ANGLE_STEP_DEG;
    if (target_deg > TARGET_ANGLE_MAX_DEG) {
        target_deg = TARGET_ANGLE_MAX_DEG;
    }
}

static void button_poll(void) {
    int64_t now = esp_timer_get_time();

    uint8_t button_read_raw = gpio_get_level(BUTTON_GPIO);

    if (button_read_raw != button_prev_read) {
        button_last_changed_us = now;
    }

    if (now - button_last_changed_us >= BUTTON_DEBOUNCE_US) {
        if (button_read_raw != button_stable_state) {
            button_stable_state = button_read_raw;

            if (button_stable_state == 0) {
                change_target_angle();
            }
        }
    }

    button_prev_read = button_read_raw;
}

static void encoder_poll(void) {
    esp_err_t err = pcnt_unit_get_count(enc_handle, &enc_count);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Get count error: %s", esp_err_to_name(err));
    }
}

static int convertDegToCount(int16_t deg) {
    return deg * ENC_COUNTS_PER_REV / 360;
}

static int16_t convertCountToDeg(int enc) {
    return enc * 360 / ENC_COUNTS_PER_REV;
}

static void calculate_error(void) {
    target_count = convertDegToCount(target_deg);
    error_count = target_count - enc_count;
}

static void log_data(bool is_init) {
    static int logged_enc_count = 0;

    if (is_init || logged_enc_count != enc_count) {
        int16_t enc_deg = convertCountToDeg(enc_count);
        int16_t error_deg = target_deg - enc_deg;

        ESP_LOGI(TAG, "Target: %4d deg (%3d count) | Current: %4d deg (%3d count) | Error: %4d deg (%3d count) | PWM duty: %4d", target_deg, target_count, enc_deg, enc_count, error_deg, error_count,
                 pwm_dc_duty);

        logged_enc_count = enc_count;
    }
}

static void pid_control(void) {
    if (error_count <= 0) {
        pwm_dc_duty = 0;
        integral = 0;
    } else {
        if (error_count <= KI_ZONE_COUNT) {
            integral += error_count * PID_DT;

            if (integral > KI_MAX_VALUE) {
                integral = KI_MAX_VALUE;
            }
        }

        float derivative = (error_count - prev_error_count) / PID_DT;

        int p_term = PID_KP * error_count;
        int i_term = PID_KI * integral;
        int d_term = PID_KD * derivative;

        if (d_term < KD_MIN_VALUE) {
            d_term = KD_MIN_VALUE;
        }

        pwm_dc_duty = PWM_STOP_DUTY + p_term + i_term + d_term;

        if (pwm_dc_duty > PWM_RUN_MAX_DUTY) {
            pwm_dc_duty = PWM_RUN_MAX_DUTY;
        }
    }

    pwm_set_duty(pwm_dc_duty);

    prev_error_count = error_count;
}

void app_main(void) {
    button_init();
    encoder_init();
    pwm_init();

    log_data(true);

    while (1) {
        button_poll();
        encoder_poll();

        calculate_error();

        pid_control();

        log_data(false);

        vTaskDelay(pdMS_TO_TICKS(SUPERLOOP_DELAY));
    }
}