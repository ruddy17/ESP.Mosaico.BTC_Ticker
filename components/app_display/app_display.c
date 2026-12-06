// SPDX-License-Identifier: Apache-2.0

#include "app_display.h"

#include <math.h>
#include <stdatomic.h>

#include "app_config.h"
#include "bsp/battery.h"
#include "bsp/esp_mosaico.h"
#include "bsp/imu.h"
#include "esp_check.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "sdkconfig.h"

static const char *TAG = "gsp_board";
enum {
    VIBE_BRIGHTNESS_DEFAULT_PERCENT = 80,
    ORIENTATION_SAMPLE_MS = 100,
    ORIENTATION_STABLE_SAMPLES = 4,
    ORIENTATION_PAUSE_TIMEOUT_MS = 500,
    ORIENTATION_STACK_BYTES = 4096,
    BATTERY_SAMPLE_MS = 30000,
    BATTERY_STACK_BYTES = 4096,
    BATTERY_UNKNOWN = -1,
};

static atomic_int battery_percent = BATTERY_UNKNOWN;

static void battery_task(void *context)
{
    (void)context;
    esp_err_t err = bsp_battery_init();
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "battery gauge unavailable: %s", esp_err_to_name(err));
        vTaskDelete(NULL);
        return;
    }
    for (;;) {
        bsp_battery_status_t battery;
        err = bsp_battery_read(&battery);
        const int percent = err == ESP_OK && battery.state_of_charge <= 100 ?
                            battery.state_of_charge : BATTERY_UNKNOWN;
        atomic_store_explicit(&battery_percent, percent, memory_order_relaxed);
        vTaskDelay(pdMS_TO_TICKS(BATTERY_SAMPLE_MS));
    }
}

esp_err_t app_display_start_battery(void)
{
    return xTaskCreate(battery_task, "ticker_battery", BATTERY_STACK_BYTES, NULL,
                       tskIDLE_PRIORITY + 1, NULL) == pdPASS ? ESP_OK : ESP_ERR_NO_MEM;
}

int app_display_battery_percent(void)
{
    return atomic_load_explicit(&battery_percent, memory_order_relaxed);
}

static bool orientation_candidate(float accel_x, float accel_y, float accel_z,
                                  bsp_display_rotation_t *out)
{
    const float horizontal = fabsf(accel_x);
    const float vertical = fabsf(accel_y);
    const float dominant = fmaxf(horizontal, vertical);
    const float magnitude_squared = accel_x * accel_x + accel_y * accel_y + accel_z * accel_z;
    if (!(magnitude_squared >= 0.64f && magnitude_squared <= 1.44f) ||
            dominant < 0.65f || dominant - fminf(horizontal, vertical) < 0.20f) {
        return false;
    }
    *out = vertical > horizontal ?
           (accel_y > 0 ? BSP_DISPLAY_ROTATE_0 : BSP_DISPLAY_ROTATE_180) :
           (accel_x > 0 ? BSP_DISPLAY_ROTATE_90 : BSP_DISPLAY_ROTATE_270);
    return true;
}

static void orientation_task(void *context)
{
    esp_gsp_handle_t ui = context;
    bsp_display_rotation_t pending = bsp_display_get_rotation();
    unsigned samples = 0;
    esp_gsp_esp_lcd_pause_t *pause = NULL;
    const TickType_t interval = pdMS_TO_TICKS(ORIENTATION_SAMPLE_MS);

    for (;;) {
        vTaskDelay(interval);
        if (pause) {
            esp_gsp_handle_t resumed = NULL;
            if (esp_gsp_esp_lcd_resume_paused(pause, &resumed) == ESP_OK) {
                ui = resumed;
                pause = NULL;
            }
            continue;
        }

        float accel_x, accel_y, accel_z;
        bsp_display_rotation_t candidate;
        if (bsp_imu_get_accel(&accel_x, &accel_y, &accel_z) != ESP_OK ||
                !orientation_candidate(accel_x, accel_y, accel_z, &candidate) ||
                candidate == bsp_display_get_rotation()) {
            samples = 0;
            continue;
        }
        if (candidate != pending) {
            pending = candidate;
            samples = 0;
        }
        if (++samples < ORIENTATION_STABLE_SAMPLES) {
            continue;
        }
        samples = 0;

        esp_gsp_esp_lcd_pause_t *token = NULL;
        esp_err_t err = esp_gsp_esp_lcd_pause(ui, ORIENTATION_PAUSE_TIMEOUT_MS, &token);
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "could not pause display for rotation: %s", esp_err_to_name(err));
            continue;
        }
        pause = token;
        err = bsp_display_set_rotation(pending);
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "could not rotate display: %s", esp_err_to_name(err));
        }
    }
}

esp_err_t app_display_start_orientation(esp_gsp_handle_t ui)
{
    ESP_RETURN_ON_FALSE(ui != NULL, ESP_ERR_INVALID_ARG, TAG, "UI is null");
    ESP_RETURN_ON_ERROR(bsp_imu_init(), TAG, "initialize orientation IMU");
    esp_err_t err = bsp_imu_start(NULL);
    if (err == ESP_OK && xTaskCreate(orientation_task, "ticker_orientation", ORIENTATION_STACK_BYTES,
                                    ui, tskIDLE_PRIORITY + 1, NULL) != pdPASS) {
        err = ESP_ERR_NO_MEM;
    }
    if (err != ESP_OK) {
        ESP_ERROR_CHECK_WITHOUT_ABORT(bsp_imu_deinit());
    }
    return err;
}

static esp_err_t board_display_init(esp_display_present_target_config_t *out_target)
{
    ESP_RETURN_ON_FALSE(out_target != NULL, ESP_ERR_INVALID_ARG, TAG,
                        "present target is null");

    const bsp_display_config_t config = BSP_DISPLAY_DEFAULT_CONFIG();
    esp_lcd_panel_handle_t panel = NULL;
    ESP_RETURN_ON_ERROR(bsp_display_new(&config, &panel), TAG,
                        "initialize CO5300");
    ESP_RETURN_ON_FALSE(panel != NULL && bsp_display_get_panel_io() != NULL,
                        ESP_ERR_INVALID_STATE, TAG, "panel/io missing");
    uint8_t brightness_percent = VIBE_BRIGHTNESS_DEFAULT_PERCENT;
    const esp_err_t settings_err = app_config_load_brightness(&brightness_percent);
    if (settings_err != ESP_OK) {
        ESP_LOGW(TAG, "brightness preference unavailable (%s); using %u%%",
                 esp_err_to_name(settings_err), (unsigned)brightness_percent);
    }
    const esp_err_t brightness_err = bsp_display_brightness_set(brightness_percent);
    if (brightness_err != ESP_OK) {
        ESP_LOGW(TAG, "could not set display brightness: %s", esp_err_to_name(brightness_err));
    }

    *out_target = (esp_display_present_target_config_t) {
        .hw = {
            .panel = panel,
            .io = bsp_display_get_panel_io(),
            .panel_type = ESP_DISPLAY_PRESENT_PANEL_IO,
            .input_pixel_format = ESP_DISPLAY_PRESENT_PIXEL_FORMAT_RGB565,
            .rotation = ESP_DISPLAY_PRESENT_ROTATE_0,
            .swap_bytes = true,
#if CONFIG_BSP_CO5300_ENABLE_TE
            .te_enabled = true,
            .te_sync = {
                .gpio_num = BSP_LCD_TE,
                .bus_freq_hz = BSP_LCD_PIXEL_CLOCK_HZ,
                .data_lines = BSP_LCD_DATA_WIDTH,
            },
#endif
        },
        .fb = {
            .mode = ESP_DISPLAY_PRESENT_MODE_AUTO,
        },
    };
    const char *te_mode = "off";
    int te_gpio = -1;
#if CONFIG_BSP_CO5300_ENABLE_TE
    te_mode = "on";
    te_gpio = BSP_LCD_TE;
#endif
    ESP_LOGI(TAG, "GSP present target %dx%d RGB565 TE=%s GPIO=%d",
             BSP_LCD_H_RES, BSP_LCD_V_RES, te_mode, te_gpio);
    return ESP_OK;
}

static esp_err_t board_touch_init(esp_lcd_touch_handle_t *out_touch)
{
    ESP_RETURN_ON_FALSE(out_touch != NULL, ESP_ERR_INVALID_ARG, TAG,
                        "touch output is null");
    const esp_err_t err = bsp_touch_new(BSP_LCD_ROTATION_DEFAULT, out_touch);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "touch unavailable (%s); continuing without it",
                 esp_err_to_name(err));
        *out_touch = NULL;
        return ESP_OK;
    }
    return ESP_OK;
}

esp_err_t app_display_init(esp_gsp_esp_lcd_config_t *out_config)
{
    ESP_RETURN_ON_FALSE(out_config != NULL, ESP_ERR_INVALID_ARG, TAG, "output is null");
    esp_gsp_esp_lcd_config_t config = ESP_GSP_ESP_LCD_CONFIG_INIT();
    /* CO5300 QSPI requires both the X origin and width in multiples of 4 pixels.
     * GSP defaults to no expansion; the BSP rounder only covers LVGL. */
    config.render_alignment = (esp_display_present_render_alignment_t) {
        .x_pixels = 4,
        .width_pixels = 4,
    };
    ESP_RETURN_ON_ERROR(board_display_init(&config.display), TAG, "display initialization");
    ESP_RETURN_ON_ERROR(board_touch_init(&config.touch), TAG, "touch initialization");
    *out_config = config;
    return ESP_OK;
}
