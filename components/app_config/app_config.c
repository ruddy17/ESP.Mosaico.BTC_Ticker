// SPDX-License-Identifier: Apache-2.0
#include "app_config.h"

#include <stdbool.h>
#include <string.h>

#include "mbedtls/platform_util.h"
#include "mosaico_recovery_contract.h"
#include "mosaico_shared.h"
#include "nvs.h"
#include "nvs_flash.h"

enum { VIBE_BRIGHTNESS_MIN_PERCENT = 20, VIBE_BRIGHTNESS_MAX_PERCENT = 100 };

static bool password_valid(const char *password)
{
    const size_t length = strlen(password);
    if (length == 0) {
        return true; /* A saved empty password represents an open network. */
    }
    if (length < 8 || length > 64) {
        return false;
    }
    for (size_t i = 0; i < length; ++i) {
        const unsigned char c = (unsigned char)password[i];
        if (length == 64) {
            if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') ||
                    (c >= 'A' && c <= 'F'))) {
                return false;
            }
        } else if (c < 0x20 || c > 0x7e) {
            return false;
        }
    }
    return true;
}

esp_err_t app_config_load_wifi(app_config_wifi_t *out)
{
    if (!out) {
        return ESP_ERR_INVALID_ARG;
    }
    mbedtls_platform_zeroize(out, sizeof(*out));
    esp_err_t err = mosaico_shared_get("wifi_ssid", out->ssid, sizeof(out->ssid));
    if (err == ESP_OK) {
        err = mosaico_shared_get("wifi_password", out->password, sizeof(out->password));
    }
    if (err == ESP_OK && (!out->ssid[0] || !password_valid(out->password))) {
        err = ESP_ERR_INVALID_ARG;
    }
    if (err != ESP_OK) {
        /* Never expose a partial pair or retain credentials from a prior read. */
        mbedtls_platform_zeroize(out, sizeof(*out));
    }
    return err;
}

esp_err_t app_config_load_brightness(uint8_t *out_percent)
{
    if (!out_percent) {
        return ESP_ERR_INVALID_ARG;
    }
    esp_err_t err = nvs_flash_init_partition(MOSAICO_SYSMETA_PARTITION);
    if (err != ESP_OK) {
        return err;
    }
    nvs_handle_t handle;
    err = nvs_open_from_partition(MOSAICO_SYSMETA_PARTITION, "vibe_prefs", NVS_READONLY, &handle);
    if (err != ESP_OK) {
        return err;
    }
    uint32_t saved;
    err = nvs_get_u32(handle, "brightness", &saved);
    nvs_close(handle);
    if (err != ESP_OK) {
        return err;
    }
    if (saved < VIBE_BRIGHTNESS_MIN_PERCENT || saved > VIBE_BRIGHTNESS_MAX_PERCENT) {
        return ESP_ERR_INVALID_ARG;
    }
    *out_percent = (uint8_t)saved;
    return ESP_OK;
}
