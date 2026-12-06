#include "app_ticker.h"

#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define GSP_BUNDLE_ENABLE_RAW_IDS
#include "bundle_gsp.h"

enum { CHART_X = 0, CHART_Y = 231, CHART_WIDTH = 480, CHART_HEIGHT = 165,
    PLOT_INSET = 5, GRID_STEP = 39, NO_SELECTION = -1,
    STATUS_PENDING = 0xf2ca55, STATUS_LIVE = 0x59dc99, STATUS_OFFLINE = 0xfa747d };

typedef struct {
    int top, bottom, body_top, body_bottom;
    uint32_t color;
} candle_pixels_t;

struct app_ticker {
    esp_gsp_handle_t ui;
    ticker_source_t source;
    void *timer;
    ticker_snapshot_t snapshot;
    candle_pixels_t chart[TICKER_MAX_CANDLES];
    unsigned chart_count;
    ticker_period_t period;
    int selected;
    unsigned battery_bars;
    uint32_t status_color;
    bool pointer_down, scrubbing, chart_dirty;
};

static void fill_chart_rect(const esp_gsp_canvas_surface_t *surface,
                            int x0, int y0, int x1, int y1, uint32_t color)
{
    if (x0 < surface->x) x0 = surface->x;
    if (y0 < surface->y) y0 = surface->y;
    if (x1 > surface->x + surface->width) x1 = surface->x + surface->width;
    if (y1 > surface->y + surface->height) y1 = surface->y + surface->height;
    if (x0 >= x1 || y0 >= y1) return;
    const unsigned red = color >> 16, green = (color >> 8) & 255, blue = color & 255;
    const uint16_t rgb565 = (uint16_t)(((red >> 3) << 11) | ((green >> 2) << 5) | (blue >> 3));
    for (int row = y0; row < y1; ++row) {
        uint8_t *line = (uint8_t *)surface->pixels + (row - surface->y) * surface->stride_bytes;
        for (int col = x0 - surface->x; col < x1 - surface->x; ++col) {
            if (surface->pixel_format == ESP_GSP_CANVAS_PIXEL_RGB565) {
                memcpy(line + 2 * col, &rgb565, sizeof(rgb565));
            } else {
                line[3 * col] = (uint8_t)red;
                line[3 * col + 1] = (uint8_t)green;
                line[3 * col + 2] = (uint8_t)blue;
            }
        }
    }
}

static void draw_chart(const esp_gsp_canvas_surface_t *surface, void *context)
{
    const app_ticker_t *ticker = context;
    const unsigned bytes_per_pixel = surface->pixel_format == ESP_GSP_CANVAS_PIXEL_RGB565 ? 2 : 3;
    for (unsigned row = 0; row < surface->height; ++row) {
        memset((uint8_t *)surface->pixels + row * surface->stride_bytes,
               0, surface->width * bytes_per_pixel);
    }
    for (int line = 4; line < CHART_HEIGHT; line += GRID_STEP) {
        fill_chart_rect(surface, 0, line, CHART_WIDTH, line + 1, 0x222729);
    }
    for (unsigned hour = 0; hour < ticker->chart_count; ++hour) {
        const candle_pixels_t *bar = &ticker->chart[hour];
        const int x = (2 * hour + 1) * CHART_WIDTH / (2 * ticker->chart_count);
        uint32_t color = bar->color;
        if ((int)hour == ticker->selected) {
            fill_chart_rect(surface, x - 6, 0, x + 6, CHART_HEIGHT, 0x303437);
        } else if (ticker->selected != NO_SELECTION) {
            color -= (color & 0xfcfcfc) >> 2;
        }
        fill_chart_rect(surface, x - 1, bar->top, x + 1, bar->bottom + 1, color);
        const int end = bar->body_bottom + (bar->body_top == bar->body_bottom ? 2 : 1);
        fill_chart_rect(surface, x - 4, bar->body_top, x + 4, end, color);
    }
}

static int plot_y(double price, double ceiling, double range)
{
    return range > 0 ? PLOT_INSET +
           (int)((ceiling - price) / range * (CHART_HEIGHT - 2 * PLOT_INSET - 1) + 0.5) :
           CHART_HEIGHT / 2;
}

static void redraw_chart(esp_gsp_handle_t ui, app_ticker_t *ticker)
{
    ticker->chart_dirty = esp_gsp_canvas_invalidate(ui, GSP_BTC_TICKER_BIND_CHART) != ESP_GSP_OK;
}

static void update_chart(esp_gsp_handle_t ui, app_ticker_t *ticker)
{
    const ticker_candle_t *candles = ticker->snapshot.candles;
    const unsigned count = ticker->snapshot.period == ticker->period &&
                           ticker->snapshot.candle_count <= TICKER_MAX_CANDLES ? ticker->snapshot.candle_count : 0;
    bool changed = ticker->chart_count != count;
    ticker->chart_count = count;
    if (!count) {
        if (changed) redraw_chart(ui, ticker);
        return;
    }
    double floor = candles[0].low, ceiling = candles[0].high;
    for (unsigned hour = 1; hour < count; ++hour) {
        if (candles[hour].low < floor) floor = candles[hour].low;
        if (candles[hour].high > ceiling) ceiling = candles[hour].high;
    }
    const double range = ceiling - floor;
    for (unsigned hour = 0; hour < count; ++hour) {
        const ticker_candle_t *candle = &candles[hour];
        const int open = plot_y(candle->open, ceiling, range);
        const int close = plot_y(candle->close, ceiling, range);
        const candle_pixels_t next = {
            .top = plot_y(candle->high, ceiling, range), .bottom = plot_y(candle->low, ceiling, range),
            .body_top = open < close ? open : close, .body_bottom = open > close ? open : close,
            .color = candle->close >= candle->open ? 0x59dc99 : 0xfa747d,
        };
        const candle_pixels_t *current = &ticker->chart[hour];
        changed |= current->top != next.top || current->bottom != next.bottom ||
                   current->body_top != next.body_top || current->body_bottom != next.body_bottom ||
                   current->color != next.color;
        ticker->chart[hour] = next;
    }
    if (changed) redraw_chart(ui, ticker);
}

static void format_price(double value, const char *prefix, char text[20])
{
    const uint32_t units = (uint32_t)(value + 0.5);
    if (units >= 1000000) {
        snprintf(text, 20, "%s%" PRIu32 ",%03" PRIu32 ",%03" PRIu32,
                 prefix, units / 1000000, units / 1000 % 1000, units % 1000);
    } else if (units >= 1000) {
        snprintf(text, 20, "%s%" PRIu32 ",%03" PRIu32,
                 prefix, units / 1000, units % 1000);
    } else {
        snprintf(text, 20, "%s%" PRIu32, prefix, units);
    }
}

static void show_price(esp_gsp_handle_t ui, const app_ticker_t *ticker)
{
    if (!ticker->snapshot.has_quote) return;
    const double price = ticker->selected >= 0 && (unsigned)ticker->selected < ticker->chart_count ?
                         ticker->snapshot.candles[ticker->selected].close :
                         ticker->snapshot.price;
    char text[20];
    format_price(price, "", text);
    gsp_btc_ticker_price_set_text(ui, text);
}

static void on_pointer(esp_gsp_handle_t ui, int32_t x, int32_t y, bool pressed, void *context)
{
    app_ticker_t *ticker = context;
    const bool inside = x >= CHART_X && x < CHART_X + CHART_WIDTH &&
                        y >= CHART_Y && y < CHART_Y + CHART_HEIGHT;
    if (!pressed) ticker->scrubbing = false;
    else if (!ticker->pointer_down) ticker->scrubbing = inside && ticker->chart_count;
    ticker->pointer_down = pressed;
    int selected = NO_SELECTION;
    if (ticker->scrubbing && ticker->chart_count) {
        const int offset = x < CHART_X ? 0 : x >= CHART_X + CHART_WIDTH ? CHART_WIDTH - 1 : x - CHART_X;
        selected = offset * ticker->chart_count / CHART_WIDTH;
    }
    if (selected != ticker->selected) {
        ticker->selected = selected;
        show_price(ui, ticker);
        redraw_chart(ui, ticker);
    }
}

static void set_status(esp_gsp_handle_t ui, app_ticker_t *ticker, uint32_t color)
{
    if (ticker->status_color != color && gsp_btc_ticker_status_set_color_rgb888(ui, color) == ESP_GSP_OK) {
        ticker->status_color = color;
    }
}

static void update_battery(esp_gsp_handle_t ui, app_ticker_t *ticker)
{
    if (!ticker->source.battery_percent) return;
    const int percent = ticker->source.battery_percent();
    const unsigned bars = percent > 0 && percent <= 100 ? (percent + 24) / 25 : 0;
    if (bars == ticker->battery_bars) return;
    static esp_err_t (*const segments[])(esp_gsp_handle_t, uint32_t) = {
        gsp_btc_ticker_battery_1_set_color_rgb888, gsp_btc_ticker_battery_2_set_color_rgb888,
        gsp_btc_ticker_battery_3_set_color_rgb888, gsp_btc_ticker_battery_4_set_color_rgb888,
    };
    for (unsigned segment = 0; segment < sizeof(segments) / sizeof(segments[0]); ++segment) {
        if (segments[segment](ui, segment < bars ? 0x9ab0a6 : 0) != ESP_GSP_OK) return;
    }
    ticker->battery_bars = bars;
}

static void render(esp_gsp_handle_t ui, void *context)
{
    app_ticker_t *ticker = context;
    ticker_snapshot_t *quote = &ticker->snapshot;
    if (ticker->chart_dirty) redraw_chart(ui, ticker);
    update_battery(ui, ticker);
    if (!ticker->source.read(quote)) {
        return;
    }
    uint32_t status = STATUS_PENDING;
    if (quote->status == TICKER_NO_WIFI || (quote->status == TICKER_OFFLINE && !quote->has_quote)) {
        status = STATUS_OFFLINE;
    } else if ((quote->status == TICKER_LIVE || quote->status == TICKER_DEMO) &&
               quote->period == ticker->period) {
        status = STATUS_LIVE;
    }
    set_status(ui, ticker, status);
    if (!quote->has_quote) {
        return;
    }
    const bool usdt = quote->currency == TICKER_USDT;
    const char *prefix = usdt ? "" : "$";
    gsp_btc_ticker_pair_set_text(ui, usdt ? "BTC / USDT" : "BTC / USD");
    char text[32];
    update_chart(ui, ticker);
    show_price(ui, ticker);
    if (ticker->chart_count) {
        memcpy(text, "LO ", 3);
        format_price(quote->low, prefix, text + 3);
        gsp_btc_ticker_low_set_text(ui, text);
        memcpy(text, "HI ", 3);
        format_price(quote->high, prefix, text + 3);
        gsp_btc_ticker_high_set_text(ui, text);
    }
    snprintf(text, sizeof(text), "24H %+.2f%%", quote->change);
    gsp_btc_ticker_change_set_text(ui, text);
    snprintf(text, sizeof(text), "%s UTC", quote->utc);
    gsp_btc_ticker_updated_set_text(ui, text);
}

static void on_event(esp_gsp_handle_t ui, const esp_gsp_event_t *event, void *context)
{
    app_ticker_t *ticker = context;
    if (gsp_btc_ticker_event_is_refresh(event)) {
        ticker->source.refresh();
    } else if (gsp_btc_ticker_event_is_cycle_period(event)) {
        static const char *const labels[] = {"24H", "1W", "1Y"};
        ticker->period = (ticker->period + 1) % TICKER_PERIOD_COUNT;
        ticker->selected = NO_SELECTION;
        ticker->scrubbing = false;
        update_chart(ui, ticker);
        show_price(ui, ticker);
        gsp_btc_ticker_period_set_text(ui, labels[ticker->period]);
        if (!ticker->chart_count) {
            gsp_btc_ticker_low_set_text(ui, "LO --");
            gsp_btc_ticker_high_set_text(ui, "HI --");
        }
        set_status(ui, ticker, STATUS_PENDING);
        ticker->source.select_period(ticker->period);
    }
}

esp_gsp_err_t app_ticker_create(esp_gsp_handle_t ui, ticker_source_t source, app_ticker_t **out)
{
    *out = NULL;
    app_ticker_t *ticker = calloc(1, sizeof(*ticker));
    if (!ticker) {
        return ESP_GSP_ERR_NO_MEM;
    }
    ticker->ui = ui;
    ticker->source = source;
    ticker->selected = NO_SELECTION;
    ticker->status_color = STATUS_PENDING;
    esp_gsp_err_t err = esp_gsp_on_event(ui, on_event, ticker);
    if (err != ESP_GSP_OK) {
        free(ticker);
        return err;
    }
    ticker->timer = esp_gsp_timer_create(ui, 250, render, ticker);
    if (!ticker->timer) {
        if (esp_gsp_on_event(ui, NULL, NULL) == ESP_GSP_OK) {
            free(ticker);
        }
        return ESP_GSP_ERR_NO_MEM;
    }
    err = esp_gsp_canvas_set_draw_cb(ui, GSP_BTC_TICKER_BIND_CHART, draw_chart, ticker);
    if (err != ESP_GSP_OK) {
        if (esp_gsp_timer_delete(ui, ticker->timer) == ESP_GSP_OK &&
                esp_gsp_on_event(ui, NULL, NULL) == ESP_GSP_OK &&
                esp_gsp_flush(ui, 250) == ESP_GSP_OK) free(ticker);
        return err;
    }
    err = esp_gsp_set_pointer_observer(ui, on_pointer, ticker);
    if (err != ESP_GSP_OK) {
        app_ticker_destroy(ticker);
        return err;
    }
    *out = ticker;
    return ESP_GSP_OK;
}

esp_gsp_err_t app_ticker_destroy(app_ticker_t *ticker)
{
    esp_gsp_err_t err = esp_gsp_set_pointer_observer(ticker->ui, NULL, NULL);
    if (err == ESP_GSP_OK) err = esp_gsp_on_event(ticker->ui, NULL, NULL);
    if (err == ESP_GSP_OK) {
        err = esp_gsp_timer_delete(ticker->ui, ticker->timer);
    }
    if (err == ESP_GSP_OK) err = esp_gsp_canvas_stop(ticker->ui, GSP_BTC_TICKER_BIND_CHART);
    if (err == ESP_GSP_OK) err = esp_gsp_flush(ticker->ui, 250);
    if (err == ESP_GSP_OK) free(ticker);
    return err;
}