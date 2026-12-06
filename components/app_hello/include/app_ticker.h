#pragma once

#include "esp_gsp.h"

enum { TICKER_HOURS = 24, TICKER_MAX_CANDLES = 28 };
typedef enum { TICKER_DAY, TICKER_WEEK, TICKER_YEAR, TICKER_PERIOD_COUNT } ticker_period_t;

typedef enum {
    TICKER_CONNECTING, TICKER_NO_WIFI, TICKER_LOADING, TICKER_LIVE,
    TICKER_OFFLINE, TICKER_DEMO,
} ticker_status_t;

typedef enum { TICKER_USD, TICKER_USDT } ticker_currency_t;

typedef struct {
    double open, high, low, close;
} ticker_candle_t;

typedef struct {
    double price, change, low, high;
    char utc[6];
    ticker_candle_t candles[TICKER_MAX_CANDLES];
    unsigned candle_count;
    ticker_period_t period;
    bool has_quote;
    ticker_status_t status;
    ticker_currency_t currency;
} ticker_snapshot_t;

typedef struct {
    bool (*read)(ticker_snapshot_t *out);
    void (*refresh)(void);
    void (*select_period)(ticker_period_t period);
    int (*battery_percent)(void);
} ticker_source_t;

typedef struct app_ticker app_ticker_t;

esp_gsp_err_t app_ticker_create(esp_gsp_handle_t ui, ticker_source_t source, app_ticker_t **out);
esp_gsp_err_t app_ticker_destroy(app_ticker_t *ticker);