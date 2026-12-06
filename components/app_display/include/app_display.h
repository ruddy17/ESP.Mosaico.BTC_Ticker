// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "esp_err.h"
#include "esp_gsp_esp_lcd.h"

#ifdef __cplusplus
extern "C" {
#endif

/** Initialize the BSP display and optional touch; fill non-NULL out_config.
 * Call once at boot before GSP; hardware ownership and timing: ../README.md.
 * Returns ESP_OK or an initialization error; output unchanged on failure. */
esp_err_t app_display_init(esp_gsp_esp_lcd_config_t *out_config);
esp_err_t app_display_start_orientation(esp_gsp_handle_t ui);

/** Start the background gauge sampler once at boot. */
esp_err_t app_display_start_battery(void);
/** Read the cached charge percentage, or -1 if unavailable. */
int app_display_battery_percent(void);

#ifdef __cplusplus
}
#endif
