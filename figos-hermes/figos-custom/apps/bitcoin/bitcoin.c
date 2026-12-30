// Bitcoin: the price (USD and EUR) and the block height from mempool.space, fetched with the
// OS's HTTPS client (fig_http.h), one request at a time (prices, then the height), every 2 minutes
// while the screen is on. Data is shown for 10 minutes; past that the values show "--" and the age says it's out of
// date (never an old value as if it were now). A failed round keeps the last data and tries again with a backoff.
//   main   the USD price under the top bar (the blind: Refresh now, About mempool.space), the EUR price, the block
//          height, the age of the data; the bottom EdgeButton: Refresh
//   tile   the USD and EUR price, the block height and the age; a tap opens the app
#include "bitcoin.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cJSON.h"
#include "esp_log.h"
#include "figos.h"

#define TAG "bitcoin"
#define REFRESH_S 120.0                   // every 2 min
#define EXPIRY_S 600.0                    // shown for 10 min, then "--"
#define STALE_S 300.0                     // the age turns to the "needs you" tone past 5 min

enum { STEP_PRICES, STEP_HEIGHT };

static struct {
    bool have;
    double fetchedAt;                     // fig_now() of the round that finished
    double usd, eur;
    long height;
} btc;

// the round in progress
static struct { bool usd, eur, height; double u, e; long h; } pend;

static int req = -1;                      // the request in flight
static int step;
static double nextTry;                    // fig_now() of the next round
static int fails;
static bool lastFailed;
static char status[48] = "Updating";      // why there's nothing (or nothing fresh) to show


static bool fresh(void) { return btc.have && fig_now() - btc.fetchedAt < EXPIRY_S; }
static bool busy(void) { return req >= 0; }

/// 1234567 → "1,234,567" (negatives kept).
static void commas(char *b, size_t n, long long v)
{
    char d[32];
    int len = snprintf(d, sizeof d, "%lld", v < 0 ? -v : v), o = 0;
    if (v < 0 && o + 1 < (int)n) b[o++] = '-';
    for (int i = 0; i < len && o + 1 < (int)n; i++) {
        b[o++] = d[i];
        int left = len - 1 - i;
        if (left > 0 && left % 3 == 0 && o + 1 < (int)n) b[o++] = ',';
    }
    b[o] = 0;
}
static void usd_text(char *b, size_t n, bool ok)
{
    if (!ok) { snprintf(b, n, "$--"); return; }
    char c[32];
    commas(c, sizeof c, llround(btc.usd));
    snprintf(b, n, "$%s", c);
}
static void eur_text(char *b, size_t n, bool ok)
{
    if (!ok) { snprintf(b, n, "\u20ac--"); return; }
    char c[32];
    commas(c, sizeof c, llround(btc.eur));
    snprintf(b, n, "\u20ac%s", c);
}
static void height_text(char *b, size_t n, bool ok)
{
    if (!ok) { snprintf(b, n, "--"); return; }
    commas(b, n, btc.height);
}

/// "Updated just now", "Updated 3 min ago", "Out of date · 12 min ago".
static void age_text(char *b, size_t n)
{
    if (!btc.have) { snprintf(b, n, "%s", busy() ? "Updating" : status); return; }
    int mins = (int)((fig_now() - btc.fetchedAt) / 60.0);
    if (!fresh()) { snprintf(b, n, "Out of date \u00b7 %d min ago", mins); return; }
    if (lastFailed) {
        if (mins < 1) snprintf(b, n, "%.32s \u00b7 last update just now", status);
        else snprintf(b, n, "%.32s \u00b7 %d min ago", status, mins);
        return;
    }
    if (mins < 1) snprintf(b, n, "Updated just now");
    else snprintf(b, n, "Updated %d min ago", mins);
}

static void fail(const fig_http_result_t *r)
{
    req = -1;
    fails++;
    lastFailed = true;
    static const int BACKOFF[] = { 30, 60, 120, 300 };
    nextTry = fig_now() + BACKOFF[fails < 4 ? fails - 1 : 3];
    snprintf(status, sizeof status, "%s", r->error == FIG_ERR_OFFLINE ? "No Wi-Fi" : r->error == FIG_ERR_TIMEOUT ? "It took too long"
             : r->status == 429 ? "Too many requests" : r->status ? "mempool.space had a problem" : "Can't reach mempool.space");
    ESP_LOGW(TAG, "step %d: HTTP %d (error %d); again in %.0f s", step, r->status, (int)r->error, nextTry - fig_now());
}

static void start_step(int s);

static void got(const fig_http_result_t *r, void *ctx)
{
    (void)ctx;
    req = -1;
    bool ok = r->status == 200 && !r->error;
    if (ok && step == STEP_PRICES) {
        const cJSON *u = r->json ? cJSON_GetObjectItem(r->json, "USD") : NULL;
        const cJSON *e = r->json ? cJSON_GetObjectItem(r->json, "EUR") : NULL;
        if (cJSON_IsNumber(u) && u->valuedouble > 0) { pend.u = u->valuedouble; pend.usd = true; }
        if (cJSON_IsNumber(e) && e->valuedouble > 0) { pend.e = e->valuedouble; pend.eur = true; }
        ok = pend.usd;
    } else if (ok && step == STEP_HEIGHT) {
        char *end = NULL;
        long h = r->body ? strtol(r->body, &end, 10) : 0;
        if (h > 0 && end && end != r->body) { pend.h = h; pend.height = true; }
        ok = pend.height;
    }
    if (!ok) { fail(r); return; }
    if (step < STEP_HEIGHT) { start_step(step + 1); return; }   // the next request only once this one is done
    // the round is complete
    btc.usd = pend.u; btc.eur = pend.eur ? pend.e : 0; btc.height = pend.h;
    btc.have = true;
    btc.fetchedAt = fig_now();
    fails = 0;
    lastFailed = false;
    nextTry = fig_now() + REFRESH_S;
    snprintf(status, sizeof status, "Updated");
    fig_comp_changed("btc.price");
    fig_comp_changed("btc.block");
}

static void start_step(int s)
{
    step = s;
    const char *url = s == STEP_PRICES ? "https://mempool.space/api/v1/prices"
                                       : "https://mempool.space/api/blocks/tip/height";
    req = fig_http_get(url, 15000, got, NULL);
    if (req < 0) {                        // busy or out of memory: try the round again later
        fails++;
        nextTry = fig_now() + 30;
        ESP_LOGW(TAG, "request not queued (%d)", req);
    }
}

static void refresh_now(void) { if (!busy()) { fails = 0; nextTry = 0; } }

static void on_frame(float dt)
{
    (void)dt;
    if (req < 0 && fig_now() >= nextTry) {
        if (fig_http_online()) {
            memset(&pend, 0, sizeof pend);
            start_step(STEP_PRICES);
            if (!btc.have && req >= 0) snprintf(status, sizeof status, "Updating");
        } else {
            nextTry = fig_now() + 10;
            if (!btc.have) snprintf(status, sizeof status, "No Wi-Fi");
        }
    }
}

// ===== the main screen =====

static const fig_screen_t MAIN;
static const fig_menu_t MENU;

enum { MR_REFRESH, MR_ABOUT, MR_N };
static char refreshSub[48];
static int menu_count(void) { return MR_N; }
static void menu_item(int i, fig_menu_item_t *o)
{
    if (i == MR_REFRESH) {
        age_text(refreshSub, sizeof refreshSub);
        o->kind = FIG_MENU_ACTION; o->icon = FIG_ICON_REFRESH; o->label = "Refresh now"; o->sub = refreshSub;
    } else { o->kind = FIG_MENU_INFO; o->icon = -1; o->label = "mempool.space"; o->sub = "Price and blocks"; }
}
static void menu_pick(int i) { if (i == MR_REFRESH) refresh_now(); }
static const fig_menu_t MENU = { .app = &BITCOIN_APP, .title = "Bitcoin", .count = menu_count, .item = menu_item, .pick = menu_pick };

static const fig_top_bar_t *bar_now(void)
{
    static fig_top_bar_t b;
    b = (fig_top_bar_t){ .n = 1, .slot = {
        { .kind = FIG_SLOT_BLIND, .icon = FIG_ICON_BOLT, .label = "Bitcoin", .menu = &MENU } } };
    return &b;
}

#define LOAD_Y 300.0f
/// Centred text in the given style, or smaller when the number grows too wide for the round glass.
static void fit_text(const fig_text_style_t *st, const char *t, const fig_xf_t *f, float y, float maxw, fig_color_t c, float a)
{
    float w = fig_text_width(st, t);
    if (w > maxw && w > 0) {
        fig_text_style_t smaller = fig_text_scaled(st, maxw / w);
        fig_text_mid(&smaller, t, f, FIG_REF_C, y, c, a);
    } else fig_text_mid(st, t, f, FIG_REF_C, y, c, a);
}

static fig_color_t age_color(void)
{
    const fig_theme_t *th = fig_theme();
    double ageS = btc.have ? fig_now() - btc.fetchedAt : 0;
    return !btc.have || !fresh() || lastFailed || ageS >= STALE_S ? th->tertiary : th->onSurfaceVariant;
}

static void main_draw(const fig_xf_t *f, float a)
{
    const fig_theme_t *th = fig_theme();
    bool ok = fresh();
    char t[40], e[40], h[32], age[80];
    usd_text(t, sizeof t, ok);
    if (!btc.have) {
        fit_text(&FIG_TYPE_NUMERAL_MEDIUM, t, f, 122, 380, th->onSurfaceVariant, a);
        fig_text_mid(&FIG_TYPE_BODY_MEDIUM, busy() ? "Getting Bitcoin data" : status, f, FIG_REF_C, 222, th->tertiary, a);
        return;
    }
    fit_text(&FIG_TYPE_NUMERAL_MEDIUM, t, f, 108, 384, ok ? th->onSurface : th->onSurfaceVariant, a);
    eur_text(e, sizeof e, ok);
    fit_text(&FIG_TYPE_DISPLAY_SMALL, e, f, 177, 360, ok ? th->onSurfaceVariant : th->outline, a);

    fig_rrect(f, FIG_REF_C - 150, 212, 300, 96, FIG_RADIUS_M, th->surfaceContainer, a);
    height_text(h, sizeof h, ok);
    fig_text_mid(&FIG_TYPE_BODY_EXTRA_SMALL, "Block height", f, FIG_REF_C, 232, th->onSurfaceVariant, a);
    fit_text(&FIG_TYPE_DISPLAY_SMALL, h, f, 276, 276, ok ? th->primary : th->outline, a);

    age_text(age, sizeof age);
    fit_text(&FIG_TYPE_BODY_SMALL, age, f, 329, 330, age_color(), a);
}
static bool loading_now(void) { return busy() && !fresh(); }
static void main_moving(const fig_xf_t *f, float a) { if (loading_now() && !btc.have) fig_loading(f, a, FIG_REF_C, LOAD_Y, FIG_LOADING_S, false); }
static bool main_box(int b[4]) { return loading_now() && !btc.have && fig_loading_box(FIG_REF_C, LOAD_Y, FIG_LOADING_S, b); }
static const char *main_edge(int *icon, bool *tonal) { *icon = FIG_ICON_REFRESH; *tonal = false; return busy() ? NULL : "Refresh"; }
static void main_edge_tap(void) { fig_sfx(FIG_SFX_CLICK); refresh_now(); }
static const fig_screen_t MAIN = { .name = "bitcoin", .app = &BITCOIN_APP, .draw = main_draw, .draw_moving = main_moving,
                                   .moving_box = main_box, .top_bar = bar_now, .edge_action = main_edge, .edge_tap = main_edge_tap };

// ===== the face: btc.price and btc.block =====

static void short_usd(char *b, size_t n)
{
    if (btc.usd >= 100000.0) snprintf(b, n, "$%.0fk", btc.usd / 1000.0);
    else if (btc.usd >= 1000.0) snprintf(b, n, "$%.1fk", btc.usd / 1000.0);
    else snprintf(b, n, "$%.0f", btc.usd);
}

static bool price_get(fig_comp_type_t type, fig_comp_data_t *d)
{
    (void)type;
    d->icon = FIG_ICON_BOLT;
    snprintf(d->title, sizeof d->title, "BTC");
    if (!btc.have) return false;
    short_usd(d->text, sizeof d->text);
    char u[16], h[16];
    usd_text(u, sizeof u, true);
    height_text(h, sizeof h, true);
    snprintf(d->long_text, sizeof d->long_text, "BTC %.14s \u00b7 #%.14s", u, h);
    snprintf(d->desc, sizeof d->desc, "Bitcoin %.14s", u);
    d->valid_until = btc.fetchedAt + EXPIRY_S;
    return true;
}

static bool block_get(fig_comp_type_t type, fig_comp_data_t *d)
{
    (void)type;
    d->icon = FIG_ICON_GRID;
    snprintf(d->title, sizeof d->title, "BLK");
    if (!btc.have) return false;
    snprintf(d->text, sizeof d->text, "%ld", btc.height);
    char h[16];
    height_text(h, sizeof h, true);
    snprintf(d->desc, sizeof d->desc, "Block %.14s", h);
    d->valid_until = btc.fetchedAt + EXPIRY_S;
    return true;
}

static const fig_comp_provider_t BTC_PRICE = { .id = "btc.price", .name = "BTC Price",
    .types = FIG_COMP_T(FIG_COMP_SHORT_TEXT) | FIG_COMP_T(FIG_COMP_LONG_TEXT), .get = price_get };
static const fig_comp_provider_t BTC_BLOCK = { .id = "btc.block", .name = "Block Height",
    .types = FIG_COMP_T(FIG_COMP_SHORT_TEXT), .get = block_get };
static const fig_comp_provider_t *const BTC_COMPS[] = { &BTC_PRICE, &BTC_BLOCK, NULL };

// ===== the tile =====

static void tile_draw(const fig_xf_t *f, float a)
{
    const fig_theme_t *th = fig_theme();
    bool ok = fresh();
    char t[40], e[40], h[32], line[80];
    usd_text(t, sizeof t, ok);
    fit_text(&FIG_TYPE_NUMERAL_MEDIUM, t, f, 150, 400, ok ? th->onSurface : th->onSurfaceVariant, a);
    if (!btc.have) {
        fig_text_mid(&FIG_TYPE_BODY_MEDIUM, busy() ? "Updating" : status, f, FIG_REF_C, 250, th->onSurfaceVariant, a);
        return;
    }
    eur_text(e, sizeof e, ok);
    fit_text(&FIG_TYPE_TITLE_LARGE, e, f, 208, 400, ok ? th->onSurfaceVariant : th->outline, a);
    fig_divider(f, a, FIG_REF_C - 120, 236, 240);
    height_text(h, sizeof h, ok);
    snprintf(line, sizeof line, "Block %s", h);
    fit_text(&FIG_TYPE_TITLE_LARGE, line, f, 270, 400, ok ? th->primary : th->outline, a);
    age_text(line, sizeof line);
    fit_text(&FIG_TYPE_BODY_SMALL, line, f, 322, 360, age_color(), a);
}
static void tile_tap(float x, float y) { (void)x; (void)y; fig_sfx(FIG_SFX_CLICK); fig_nav_open_from(FIG_REF_C, FIG_REF_C, 120); fig_nav_push(&MAIN, FIG_ENTER_PUSH); }
static const fig_tile_t TILE = { .draw = tile_draw, .tap = tile_tap };

// ===== the app =====

static void on_open(void)
{
    if (fig_nav_has(&MAIN)) fig_nav_jump(NULL);
    fig_nav_push(&MAIN, FIG_ENTER_PUSH);
    if (!fresh() && !busy()) nextTry = 0;
}
// the console (a developer's aid): bitcoin refresh; bitcoin age SECONDS (pretend the data is that old)
static void cmd(const char *a, const char *rest)
{
    char buf[48], w[12] = "";
    int n = 0;
    snprintf(buf, sizeof buf, "%s %s", a ? a : "", rest ? rest : "");
    sscanf(buf, "%11s %d", w, &n);
    if (!strcmp(w, "refresh")) refresh_now();
    else if (!strcmp(w, "age") && btc.have) { btc.fetchedAt = fig_now() - n; nextTry = fig_now() + 3600; fig_comp_changed("btc.price"); fig_comp_changed("btc.block"); }
}
static void on_start(void) { fig_console_add("bitcoin", cmd); }

const fig_app_t BITCOIN_APP = {
    .id = "bitcoin", .name = "Bitcoin", .icon = FIG_ICON_BOLT, .seed = 0xF7931A,
    .on_start = on_start, .on_frame = on_frame, .on_open = on_open, .tile = &TILE, .complications = BTC_COMPS,
};
