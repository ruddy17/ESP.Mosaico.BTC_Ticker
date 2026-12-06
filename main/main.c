// SPDX-License-Identifier: Apache-2.0
#include "app_display.h"
#include "app_market.h"
#include "esp_iris.h"
#include "esp_log.h"
#include "iris_ota_support.h"
#include "iris_screen_mirror.h"
#include "nvs_flash.h"
#include "ui_bundle.h"

static const char *TAG = "btc_ticker";

/* The composition root retains owned handles, never controller internals. */
static struct {
    esp_gsp_handle_t ui;
    app_ticker_t *ticker;
} application;

void app_main(void)
{
    ESP_ERROR_CHECK_WITHOUT_ABORT(esp_iris_boot_probe());
    ESP_ERROR_CHECK(nvs_flash_init());
    /* Recovery must remain reachable even when the UI bundle cannot be loaded. */
    iris_ota_support_start();

    esp_gsp_config_t config;
    const esp_err_t err = ui_bundle_open(&config);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "GSP UI unavailable (0x%x); Recovery RPC remains active", err);
        return;
    }
    esp_gsp_esp_lcd_config_t display;
    const esp_err_t display_err = app_display_init(&display);
    if (display_err != ESP_OK) {
        ESP_LOGE(TAG, "Display unavailable (0x%x); Recovery RPC remains active", display_err);
        return;
    }
    ESP_ERROR_CHECK(iris_screen_mirror_init());
    ESP_ERROR_CHECK(esp_gsp_esp_lcd_start(&config, &display, &application.ui));
    ESP_ERROR_CHECK(iris_screen_mirror_attach(application.ui));
    ticker_source_t source;
    const esp_err_t market_err = app_market_start(&source);
    if (market_err == ESP_OK) {
        ESP_ERROR_CHECK_WITHOUT_ABORT(app_display_start_battery());
        source.battery_percent = app_display_battery_percent;
        ESP_ERROR_CHECK_WITHOUT_ABORT(app_ticker_create(application.ui, source, &application.ticker));
    } else {
        ESP_LOGE(TAG, "Market source failed to start: %s", esp_err_to_name(market_err));
    }
    ESP_LOGI(TAG, "BTC ticker dashboard ready");
    ESP_ERROR_CHECK_WITHOUT_ABORT(app_display_start_orientation(application.ui));
}
