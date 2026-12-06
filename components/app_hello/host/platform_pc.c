#include "app_ticker.h"
#include "gsp_sim_bridge.h"

#include <stdio.h>

static app_ticker_t *ticker;
static unsigned requests;
static bool dirty = true;
static ticker_period_t period;

static bool read_quote(ticker_snapshot_t *quote)
{
    if (!dirty) {
        return false;
    }
    dirty = false;
    *quote = (ticker_snapshot_t) {
        .price = requests ? 68480.25 : 106428.15, .change = 2.48,
        .utc = "10:37",
        .has_quote = true, .status = requests >= 2 ? TICKER_OFFLINE : TICKER_DEMO,
        .currency = requests ? TICKER_USD : TICKER_USDT,
        .period = period,
        .candle_count = period == TICKER_WEEK ? TICKER_MAX_CANDLES : TICKER_HOURS,
    };
    static const int closes[] = {4, 7, 5, 8, 12, 14, 12, 15, 17, 21, 19, 23,
                                 21, 20, 24, 27, 24, 26, 29, 27, 29, 34, 31, 34};
    const double scale = period == TICKER_YEAR ? 1100 : period == TICKER_WEEK ? 300 : 100;
    for (unsigned hour = 0; hour < quote->candle_count; ++hour) {
        const double open = 103000 + scale * (hour ? closes[(hour - 1) % TICKER_HOURS] : 2);
        const double close = 103000 + scale * closes[hour % TICKER_HOURS];
        quote->candles[hour] = (ticker_candle_t){
            .open = open, .close = close,
            .high = (open > close ? open : close) + 100 + 40 * (hour % 4),
            .low = (open < close ? open : close) - 100 - 40 * (hour % 3),
        };
        if (!hour || quote->candles[hour].low < quote->low) quote->low = quote->candles[hour].low;
        if (!hour || quote->candles[hour].high > quote->high) quote->high = quote->candles[hour].high;
    }
        fprintf(stderr, "ticker_demo: requests=%u period=%u bars=%u status=%s price=%.2f\n", requests,
            (unsigned)period, quote->candle_count, quote->status == TICKER_OFFLINE ? "STALE" : "DEMO", quote->price);
    return true;
}

static void refresh(void)
{
    ++requests;
    dirty = true;
}

static void select_period(ticker_period_t next)
{
    period = next;
    dirty = true;
}

static int battery_percent(void)
{
    return 65;
}

esp_gsp_err_t gsp_bridge_app_init(esp_gsp_handle_t ui)
{
    return app_ticker_create(ui, (ticker_source_t){
        .read = read_quote, .refresh = refresh, .select_period = select_period,
        .battery_percent = battery_percent,
    }, &ticker);
}

void gsp_bridge_app_deinit(esp_gsp_handle_t ui)
{
    (void)ui;
    if (ticker) {
        app_ticker_destroy(ticker);
    }
}