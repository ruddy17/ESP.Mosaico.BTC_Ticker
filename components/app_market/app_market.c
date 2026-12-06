#include "app_market.h"

#include <math.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "app_config.h"
#include "cJSON.h"
#include "esp_crt_bundle.h"
#include "esp_event.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "esp_netif_sntp.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "mbedtls/platform_util.h"
#include "nvs.h"

#define COINBASE "https://api.exchange.coinbase.com/products/BTC-USD"
#define BINANCE "https://data-api.binance.vision/api/v3"

enum {
    IP_READY = BIT0, RESPONSE_BYTES = 8192, HOUR_SECONDS = 3600, HISTORY_BATCH = 28,
    YEAR_DAYS = 365,
    REQUEST_TIMEOUT_MS = 7000, CONNECT_TIMEOUT_MS = 12000,
    MIN_REFRESH_MS = 5000, AUTO_REFRESH_MS = 60000, MAX_TICKER_AGE_SECONDS = 300,
};

static struct {
    EventGroupHandle_t network;
    QueueHandle_t snapshots;
    TaskHandle_t worker;
    atomic_uint period;
} market;

static const struct {
    const char *interval;
    unsigned seconds, slots, bars;
} periods[TICKER_PERIOD_COUNT] = {
    [TICKER_DAY] = {"1h", HOUR_SECONDS, TICKER_HOURS, TICKER_HOURS},
    [TICKER_WEEK] = {"6h", 6 * HOUR_SECONDS, TICKER_MAX_CANDLES, TICKER_MAX_CANDLES},
    [TICKER_YEAR] = {"1d", 24 * HOUR_SECONDS, YEAR_DAYS, TICKER_HOURS},
};

static struct {
    time_t end;
    ticker_currency_t currency;
    ticker_candle_t bars[TICKER_MAX_CANDLES];
} history[TICKER_PERIOD_COUNT];

static void network_event(void *context, esp_event_base_t base, int32_t id, void *data)
{
    (void)context;
    (void)data;
    if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        xEventGroupSetBits(market.network, IP_READY);
    } else {
        xEventGroupClearBits(market.network, IP_READY);
    }
}

static esp_err_t start_wifi(void)
{
    app_config_wifi_t saved;
    esp_err_t err = app_config_load_wifi(&saved);
    if (err != ESP_OK) {
        return err;
    }
    wifi_config_t *config = calloc(1, sizeof(*config));
    if (!config) {
        mbedtls_platform_zeroize(&saved, sizeof(saved));
        return ESP_ERR_NO_MEM;
    }
    memcpy(config->sta.ssid, saved.ssid, strlen(saved.ssid));
    memcpy(config->sta.password, saved.password, strlen(saved.password));
    mbedtls_platform_zeroize(&saved, sizeof(saved));
    err = esp_netif_init();
    if (err == ESP_OK) {
        err = esp_event_loop_create_default();
        if (err == ESP_ERR_INVALID_STATE) {
            err = ESP_OK;
        }
    }
    esp_netif_t *station = err == ESP_OK ? esp_netif_create_default_wifi_sta() : NULL;
    if (err == ESP_OK && !station) {
        err = ESP_ERR_NO_MEM;
    }
    bool wifi_initialized = false, disconnect_registered = false, ip_registered = false;
    if (err == ESP_OK) {
        wifi_init_config_t init = WIFI_INIT_CONFIG_DEFAULT();
        err = esp_wifi_init(&init);
        wifi_initialized = err == ESP_OK;
    }
    if (err == ESP_OK) {
        err = esp_event_handler_register(WIFI_EVENT, WIFI_EVENT_STA_DISCONNECTED, network_event, NULL);
        disconnect_registered = err == ESP_OK;
    }
    if (err == ESP_OK) {
        err = esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP, network_event, NULL);
        ip_registered = err == ESP_OK;
    }
    if (err == ESP_OK) err = esp_wifi_set_storage(WIFI_STORAGE_RAM);
    if (err == ESP_OK) err = esp_wifi_set_mode(WIFI_MODE_STA);
    if (err == ESP_OK) err = esp_wifi_set_config(WIFI_IF_STA, config);
    mbedtls_platform_zeroize(config, sizeof(*config));
    free(config);
    if (err == ESP_OK) err = esp_wifi_start();
    if (err == ESP_OK) ESP_ERROR_CHECK_WITHOUT_ABORT(esp_wifi_set_ps(WIFI_PS_MIN_MODEM));
    if (err != ESP_OK) {
        if (ip_registered) esp_event_handler_unregister(IP_EVENT, IP_EVENT_STA_GOT_IP, network_event);
        if (disconnect_registered) esp_event_handler_unregister(WIFI_EVENT, WIFI_EVENT_STA_DISCONNECTED, network_event);
        if (wifi_initialized) esp_wifi_deinit();
        if (station) esp_netif_destroy_default_wifi(station);
    }
    return err;
}

static cJSON *get_json(const char *url, char *body)
{
    const esp_http_client_config_t config = {
        .url = url, .timeout_ms = REQUEST_TIMEOUT_MS, .crt_bundle_attach = esp_crt_bundle_attach,
        .disable_auto_redirect = true, .user_agent = "ESP-Mosaico BTC Ticker",
    };
    esp_http_client_handle_t http = esp_http_client_init(&config);
    if (!http) {
        return NULL;
    }
    cJSON *json = NULL;
    if (esp_http_client_open(http, 0) == ESP_OK && esp_http_client_fetch_headers(http) >= 0 &&
            esp_http_client_get_status_code(http) == 200) {
        const int length = esp_http_client_read_response(http, body, RESPONSE_BYTES - 1);
        if (length > 0 && esp_http_client_is_complete_data_received(http)) {
            body[length] = '\0';
            json = cJSON_ParseWithLengthOpts(body, length + 1, NULL, true);
        }
    }
    esp_http_client_cleanup(http);
    return json;
}

static bool valid_price(double value)
{
    return isfinite(value) && value >= 0.01 && value < 1000000;
}

static double json_decimal(const cJSON *item)
{
    if (cJSON_IsNumber(item)) return cJSON_GetNumberValue(item);
    const char *text = cJSON_GetStringValue(item);
    if (!text) return NAN;
    char *end;
    const double value = strtod(text, &end);
    return text != end && !*end ? value : NAN;
}

static bool price_field(const cJSON *stats, const char *key, double *out)
{
    const double value = json_decimal(cJSON_GetObjectItemCaseSensitive(stats, key));
    if (!valid_price(value)) return false;
    *out = value;
    return true;
}

static bool read_candles(const cJSON *candles, time_t from, unsigned seconds, unsigned count,
                         bool usdt, ticker_candle_t *bars)
{
    if (!cJSON_IsArray(candles)) return false;
    const double clock_scale = usdt ? 1000.0 : 1.0;
    uint32_t seen = 0;
    const cJSON *candle;
    cJSON_ArrayForEach(candle, candles) {
        const cJSON *stamp = cJSON_GetArrayItem(candle, 0);
        if (!cJSON_IsNumber(stamp)) continue;
        const double delta = cJSON_GetNumberValue(stamp) / clock_scale - (double)from;
        if (!(delta >= 0 && delta < count * seconds && fmod(delta, seconds) == 0)) continue;
        const ticker_candle_t bar = {
            .open = json_decimal(cJSON_GetArrayItem(candle, usdt ? 1 : 3)),
            .high = json_decimal(cJSON_GetArrayItem(candle, 2)),
            .low = json_decimal(cJSON_GetArrayItem(candle, usdt ? 3 : 1)),
            .close = json_decimal(cJSON_GetArrayItem(candle, 4)),
        };
        if (!valid_price(bar.open) || !valid_price(bar.high) || !valid_price(bar.low) ||
                !valid_price(bar.close) || bar.low > fmin(bar.open, bar.close) ||
                bar.high < fmax(bar.open, bar.close)) return false;
        const unsigned slot = (unsigned)delta / seconds;
        if (seen & (1U << slot)) return false;
        bars[slot] = bar;
        seen |= 1U << slot;
    }
    return seen == (1U << count) - 1;
}

static bool format_utc(time_t moment, const char *format, char *text, size_t size)
{
    struct tm utc;
    return gmtime_r(&moment, &utc) && strftime(text, size, format, &utc) > 0;
}

static bool fetch_history(char *body, time_t now, ticker_snapshot_t *quote)
{
    const ticker_period_t period = quote->period;
    const unsigned seconds = periods[period].seconds;
    const unsigned slots = periods[period].slots;
    const unsigned bars = periods[period].bars;
    const time_t end = now - now % seconds;
    const time_t start = end - slots * seconds;
    const bool usdt = quote->currency == TICKER_USDT;
    if (history[period].end == end && history[period].currency == quote->currency) {
        memcpy(quote->candles, history[period].bars, bars * sizeof(*quote->candles));
    } else {
        ticker_candle_t batch[HISTORY_BATCH];
        for (unsigned offset = 0; offset < slots; offset += HISTORY_BATCH) {
            if (atomic_load(&market.period) != period) return false;
            const unsigned remaining = slots - offset;
            const unsigned count = remaining < HISTORY_BATCH ? remaining : HISTORY_BATCH;
            const time_t from = start + offset * seconds;
            const time_t until = from + count * seconds;
            char url[192];
            if (usdt) {
                snprintf(url, sizeof(url), BINANCE "/klines?symbol=BTCUSDT&interval=%s&limit=%u"
                         "&startTime=%lld&endTime=%lld", periods[period].interval, count,
                         (long long)from * 1000, (long long)until * 1000 - 1);
            } else {
                char from_iso[21], until_iso[21];
                const char *iso = "%Y-%m-%dT%H:%M:%SZ";
                if (!format_utc(from, iso, from_iso, sizeof(from_iso)) ||
                        !format_utc(until, iso, until_iso, sizeof(until_iso))) return false;
                snprintf(url, sizeof(url), COINBASE "/candles?granularity=%u&start=%s&end=%s",
                         seconds, from_iso, until_iso);
            }
            cJSON *json = get_json(url, body);
            const bool complete = read_candles(json, from, seconds, count, usdt, batch);
            cJSON_Delete(json);
            if (!complete) return false;
            for (unsigned index = 0; index < count; ++index) {
                const unsigned slot = offset + index;
                const unsigned bucket = slot * bars / slots;
                ticker_candle_t *bar = &quote->candles[bucket];
                if (!slot || bucket != (slot - 1) * bars / slots) {
                    *bar = batch[index];
                } else {
                    bar->high = fmax(bar->high, batch[index].high);
                    bar->low = fmin(bar->low, batch[index].low);
                    bar->close = batch[index].close;
                }
            }
        }
        memcpy(history[period].bars, quote->candles, bars * sizeof(*quote->candles));
        history[period].currency = quote->currency;
        history[period].end = end;
    }
    quote->candle_count = bars;
    quote->high = quote->candles[0].high;
    quote->low = quote->candles[0].low;
    for (unsigned index = 1; index < bars; ++index) {
        quote->high = fmax(quote->high, quote->candles[index].high);
        quote->low = fmin(quote->low, quote->candles[index].low);
    }
    return true;
}

static bool fetch_quote(char *body, ticker_currency_t currency, ticker_period_t period, ticker_snapshot_t *quote)
{
    const bool usdt = currency == TICKER_USDT;
    cJSON *stats = get_json(usdt ? BINANCE "/ticker/24hr?symbol=BTCUSDT" : COINBASE "/stats", body);
    double open;
    const time_t now = time(NULL);
    const char *symbol = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(stats, "symbol"));
    const double close_time = cJSON_GetNumberValue(cJSON_GetObjectItemCaseSensitive(stats, "closeTime")) / 1000.0;
    const bool current_market = !usdt || (symbol && strcmp(symbol, "BTCUSDT") == 0 &&
                                         fabs((double)now - close_time) <= MAX_TICKER_AGE_SECONDS);
    const bool has_stats = current_market && price_field(stats, usdt ? "lastPrice" : "last", &quote->price) &&
                           price_field(stats, usdt ? "openPrice" : "open", &open);
    cJSON_Delete(stats);
    if (!has_stats) return false;
    quote->change = 100.0 * (quote->price - open) / open;
    if (fabs(quote->change) >= 1000) return false;

    quote->currency = currency;
    quote->period = period;
    return fetch_history(body, now, quote) && format_utc(time(NULL), "%H:%M", quote->utc, sizeof(quote->utc));
}

static void poll_market(void *context)
{
    (void)context;
    ticker_snapshot_t last = {.status = TICKER_CONNECTING};
    ticker_snapshot_t next = {0};
    esp_err_t err = start_wifi();
    char *body = err == ESP_OK ? malloc(RESPONSE_BYTES) : NULL;
    if (!body) {
        last.status = err == ESP_ERR_NVS_NOT_FOUND ? TICKER_NO_WIFI : TICKER_OFFLINE;
        xQueueOverwrite(market.snapshots, &last);
        for (;;) ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
    }
    bool sntp_started = false;
    for (;;) {
        last.status = last.has_quote ? TICKER_LOADING : TICKER_CONNECTING;
        xQueueOverwrite(market.snapshots, &last);
        if (!(xEventGroupGetBits(market.network) & IP_READY)) {
            esp_wifi_connect();
        }
        const bool online = xEventGroupWaitBits(market.network, IP_READY, pdFALSE, pdTRUE,
                                               pdMS_TO_TICKS(CONNECT_TIMEOUT_MS)) & IP_READY;
        if (online && !sntp_started) {
            esp_sntp_config_t sntp = ESP_NETIF_SNTP_DEFAULT_CONFIG("pool.ntp.org");
            sntp_started = esp_netif_sntp_init(&sntp) == ESP_OK;
        }
        if (online && sntp_started && time(NULL) < 1700000000) {
            esp_netif_sntp_sync_wait(pdMS_TO_TICKS(8000));
        }
        const bool clock_ready = time(NULL) >= 1700000000;
        const ticker_period_t period = atomic_load(&market.period);
        const ticker_currency_t preferred = last.currency;
        const ticker_currency_t fallback = preferred == TICKER_USD ? TICKER_USDT : TICKER_USD;
        const bool fetched = online && clock_ready && (fetch_quote(body, preferred, period, &next) ||
                     (atomic_load(&market.period) == period && fetch_quote(body, fallback, period, &next)));
        if (atomic_load(&market.period) != period) continue;
        if (fetched) {
            next.has_quote = true;
            next.status = TICKER_LIVE;
            last = next;
            ESP_LOGI("app_market", "Updated %s quote at %s UTC",
                     last.currency == TICKER_USDT ? "Binance BTC/USDT" : "Coinbase BTC/USD", last.utc);
        } else {
            last.status = TICKER_OFFLINE;
            ESP_LOGW("app_market", "Quote unavailable (wifi=%d, time_ready=%d)", online, time(NULL) >= 1700000000);
        }
        xQueueOverwrite(market.snapshots, &last);
        vTaskDelay(pdMS_TO_TICKS(MIN_REFRESH_MS));
        ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(AUTO_REFRESH_MS - MIN_REFRESH_MS));
    }
}

static bool read_snapshot(ticker_snapshot_t *out)
{
    return xQueueReceive(market.snapshots, out, 0) == pdPASS;
}

static void request_refresh(void)
{
    xTaskNotifyGive(market.worker);
}

static void select_period(ticker_period_t period)
{
    atomic_store(&market.period, period);
    request_refresh();
}

esp_err_t app_market_start(ticker_source_t *source)
{
    if (!source || market.worker) return ESP_ERR_INVALID_STATE;
    market.network = xEventGroupCreate();
    market.snapshots = xQueueCreate(1, sizeof(ticker_snapshot_t));
    if (!market.network || !market.snapshots ||
            xTaskCreate(poll_market, "btc_market", 8192, NULL, 4, &market.worker) != pdPASS) {
        if (market.network) vEventGroupDelete(market.network);
        if (market.snapshots) vQueueDelete(market.snapshots);
        return ESP_ERR_NO_MEM;
    }
    *source = (ticker_source_t){
        .read = read_snapshot, .refresh = request_refresh, .select_period = select_period,
    };
    return ESP_OK;
}