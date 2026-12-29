// Homey: a controller for Homey Pro over the local network, straight from the board (plain HTTP to the Homey Web API,
// fig_http.h), one request at a time:
//   GET  http://HOST/api/manager/devices/device/ID                  one device (never the whole device list: 64 KB limit)
//   PUT  http://HOST/api/manager/devices/device/ID/capability/onoff/ {"value":true|false}
//
// Settings (the app's own, set over USB; figOS names an app's setting APP/KEY on the console):
//   homey/host      the Homey Pro's IP or name on the LAN (e.g. 192.168.1.50; "http://" and a port are fine too)
//   homey/token     a Homey API key (Homey app > Settings > API keys) with device read and control rights
//   homey/dining    the dining room light's device ID
//   homey/living    the living room light's device ID
//   homey/kitchen   the kitchen light's device ID
//   homey/vacuum    the Dreame vacuum's device ID
//   e.g.  bin/figos-board set homey/host 192.168.1.50      bin/figos-board set homey/token   (asked, not shown)
//
//   main   a list: Dining + Living (both off if both are on, else both on), Dining, Living, Kitchen (each with its
//          switch), the Dreame vacuum (its state and battery), the age of the status; the Refresh footer (EdgeButton).
//          Not set up yet: how to set homey/host and homey/token over USB.
//   tile   how many of the lights are on, and the vacuum's state and battery; a tap opens the app
#include "homey.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cJSON.h"
#include "esp_log.h"
#include "figos.h"

#define TAG "homey"
#define REFRESH_S 30.0                    // status every 30 s
#define EXPIRY_S 300.0                    // status shown for 5 min, then "unknown"
#define NDEV 4
#define TOKEN_MAX 236                     // "Authorization" + ": " + "Bearer " + token <= FIG_HTTP_HEADER_MAX (256)

enum { D_DINING, D_LIVING, D_KITCHEN, D_VACUUM };
static const char *const KEY[NDEV] = { "homey.dining", "homey.living", "homey.kitchen", "homey.vacuum" };

typedef struct {
    char id[48];
    bool known;                           // a status came back
    bool on;                              // lights: onoff
    bool hasOn;
    int battery;                          // vacuum: -1 unknown
    char state[24];                       // vacuum
} hdev_t;

static struct {
    char host[80];
    char token[TOKEN_MAX + 1];
    hdev_t d[NDEV];
    double fetchedAt;
    bool have;
} H;

static int req = -1;
static double nextTry;
static int fails;
static bool lastFailed;
static char status[64] = "Updating";
static double cfgAt = -100;                // last time the settings were read

// jobs: GETs of each configured device in turn, and PUTs of onoff (a toggle), in order
enum { J_NONE, J_GET, J_PUT };
static struct { int kind, dev; bool value; } job, queue[8];
static int nq, qi;
static bool roundOk;

static bool configured(void) { return H.host[0] && H.token[0]; }
static bool busy(void) { return req >= 0 || qi < nq; }
static bool fresh(void) { return H.have && fig_now() - H.fetchedAt < EXPIRY_S; }

static void read_config(void)
{
    char host[80] = "", tok[TOKEN_MAX + 8] = "";
    fig_settings_get(&HOMEY_APP, "homey.host", host, sizeof host);
    fig_settings_get(&HOMEY_APP, "homey.token", tok, sizeof tok);
    // host: drop a scheme, a trailing path and spaces
    char *h = host;
    while (*h == ' ') h++;
    if (!strncmp(h, "http://", 7)) h += 7;
    else if (!strncmp(h, "https://", 8)) h += 8;
    char *slash = strchr(h, '/');
    if (slash) *slash = 0;
    size_t hl = strlen(h);
    while (hl && h[hl - 1] == ' ') h[--hl] = 0;
    char *t = tok;
    if (!strncmp(t, "Bearer ", 7)) t += 7;
    size_t tl = strlen(t);
    while (tl && (t[tl - 1] == ' ' || t[tl - 1] == '\n' || t[tl - 1] == '\r')) t[--tl] = 0;
    bool changed = strcmp(h, H.host) || strcmp(t, H.token);
    snprintf(H.host, sizeof H.host, "%s", h);
    if (tl > TOKEN_MAX) { ESP_LOGW(TAG, "homey.token is longer than %d characters: not used", TOKEN_MAX); t[0] = 0; }
    snprintf(H.token, sizeof H.token, "%s", t);
    for (int i = 0; i < NDEV; i++) {
        char id[48] = "";
        fig_settings_get(&HOMEY_APP, KEY[i], id, sizeof id);
        char *p = id;
        while (*p == ' ') p++;
        size_t n = strlen(p);
        while (n && p[n - 1] == ' ') p[--n] = 0;
        for (char *q = p; *q; q++) if (!((*q >= '0' && *q <= '9') || (*q >= 'a' && *q <= 'z') || (*q >= 'A' && *q <= 'Z') || *q == '-')) { *q = 0; break; }
        if (strcmp(p, H.d[i].id)) { changed = true; snprintf(H.d[i].id, sizeof H.d[i].id, "%s", p); H.d[i].known = false; }
    }
    if (changed) { H.have = false; fails = 0; nextTry = 0; snprintf(status, sizeof status, "Updating"); }
    cfgAt = fig_now();
}

static void auth_header(char *b, size_t n) { snprintf(b, n, "Bearer %s", H.token); }

static const cJSON *cap(const cJSON *dev, const char *name)
{
    const cJSON *o = cJSON_GetObjectItem(dev, "capabilitiesObj");
    const cJSON *c = o ? cJSON_GetObjectItem(o, name) : NULL;
    return c ? cJSON_GetObjectItem(c, "value") : NULL;
}

static void parse_device(int i, const cJSON *j)
{
    hdev_t *d = &H.d[i];
    if (i != D_VACUUM) {
        const cJSON *v = cap(j, "onoff");
        d->hasOn = cJSON_IsBool(v);
        d->on = cJSON_IsTrue(v);
        d->known = d->hasOn;
        return;
    }
    const cJSON *b = cap(j, "measure_battery");
    d->battery = cJSON_IsNumber(b) ? (int)lround(b->valuedouble) : -1;
    const cJSON *s = cap(j, "vacuumcleaner_state");
    if (!cJSON_IsString(s)) s = cap(j, "state");
    d->state[0] = 0;
    if (cJSON_IsString(s) && s->valuestring) snprintf(d->state, sizeof d->state, "%s", s->valuestring);
    else {
        const cJSON *o = cap(j, "onoff");
        if (cJSON_IsBool(o)) snprintf(d->state, sizeof d->state, "%s", cJSON_IsTrue(o) ? "on" : "off");
    }
    d->known = d->state[0] || d->battery >= 0;
}

/// "cleaning" → "Cleaning"; "charging_complete" → "Charging complete".
static void state_word(char *b, size_t n, const char *s)
{
    size_t o = 0;
    for (; *s && o + 1 < n; s++, o++) b[o] = *s == '_' ? ' ' : *s;
    b[o] = 0;
    if (b[0] >= 'a' && b[0] <= 'z') b[0] = (char)(b[0] - 'a' + 'A');
}

static void pump(void);

static void done_job(bool ok, const fig_http_result_t *r)
{
    req = -1;
    if (job.kind == J_GET) {
        if (ok) parse_device(job.dev, r->json);
        else roundOk = false;
    } else if (job.kind == J_PUT) {
        if (ok && job.dev < D_VACUUM) { H.d[job.dev].on = job.value; H.d[job.dev].known = true; }
        else if (!ok) {
            snprintf(status, sizeof status, "%s", r->error == FIG_ERR_TIMEOUT ? "Didn't hear back" : r->status == 401 || r->status == 403 ? "Homey refused the key" : "Couldn't switch it");
            lastFailed = true;
        }
        if (qi >= nq) {                   // after the last change: read everything again
            nq = qi = 0;
            nextTry = fig_now() + 1.0;
        }
    }
    job.kind = J_NONE;
    pump();
}

static void got(const fig_http_result_t *r, void *ctx)
{
    (void)ctx;
    bool ok = !r->error && r->status >= 200 && r->status < 300 && (job.kind != J_GET || r->json);
    if (!ok) ESP_LOGW(TAG, "%s device %d: HTTP %d (error %d)", job.kind == J_GET ? "GET" : "PUT", job.dev, r->status, (int)r->error);
    if (!ok && job.kind == J_GET) {
        snprintf(status, sizeof status, "%s", r->error == FIG_ERR_OFFLINE ? "No Wi-Fi" : r->error == FIG_ERR_TIMEOUT ? "Homey took too long"
                 : r->status == 401 || r->status == 403 ? "Homey refused the key" : r->status == 404 ? "A device ID wasn't found" : "Can't reach Homey");
    }
    done_job(ok, r);
}

static bool send_job(void)
{
    char url[FIG_HTTP_URL_MAX], auth[FIG_HTTP_HEADER_MAX];
    auth_header(auth, sizeof auth);
    fig_http_header_t hd[] = { { "Authorization", auth } };
    const char *id = H.d[job.dev].id;
    int id_;
    if (job.kind == J_GET) {
        snprintf(url, sizeof url, "http://%s/api/manager/devices/device/%s", H.host, id);
        id_ = fig_http_request(&(fig_http_request_t){ .method = "GET", .url = url, .headers = hd, .nheaders = 1, .timeout_ms = 8000 }, got, NULL);
    } else {
        const char *body = job.value ? "{\"value\":true}" : "{\"value\":false}";
        snprintf(url, sizeof url, "http://%s/api/manager/devices/device/%s/capability/onoff/", H.host, id);
        id_ = fig_http_request(&(fig_http_request_t){ .method = "PUT", .url = url, .headers = hd, .nheaders = 1,
                                                      .body = body, .len = (int)strlen(body), .timeout_ms = 8000 }, got, NULL);
    }
    if (id_ < 0) { ESP_LOGW(TAG, "request not queued (%d)", id_); return false; }
    req = id_;
    return true;
}

static void start_round(void)
{
    nq = qi = 0;
    roundOk = true;
    for (int i = 0; i < NDEV; i++) if (H.d[i].id[0]) queue[nq++] = (typeof(queue[0])){ J_GET, i, false };
    if (!nq) { snprintf(status, sizeof status, "No device IDs set"); nextTry = fig_now() + 30; return; }
    pump();
}

static void pump(void)
{
    if (req >= 0) return;
    while (qi < nq) {
        job = queue[qi++];
        if (!H.d[job.dev].id[0]) continue;
        if (!fig_http_online()) {
            snprintf(status, sizeof status, "No Wi-Fi");
            qi = nq = 0; job.kind = J_NONE; nextTry = fig_now() + 10;
            return;
        }
        if (send_job()) return;
        qi = nq = 0; job.kind = J_NONE; nextTry = fig_now() + 10;
        return;
    }
    // the queue is done
    if (job.kind == J_GET || (nq && queue[nq - 1].kind == J_GET)) {
        if (roundOk) {
            H.have = true; H.fetchedAt = fig_now(); fails = 0; lastFailed = false;
            snprintf(status, sizeof status, "Updated");
            nextTry = fig_now() + REFRESH_S;
        } else {
            fails++; lastFailed = true;
            static const int BACKOFF[] = { 15, 30, 60, 120 };
            nextTry = fig_now() + BACKOFF[fails < 4 ? fails - 1 : 3];
        }
    }
    nq = qi = 0;
    job.kind = J_NONE;
}

static void enqueue_put(int dev, bool value)
{
    if (nq >= 8 || !H.d[dev].id[0]) return;
    queue[nq++] = (typeof(queue[0])){ J_PUT, dev, value };
}

/// A tap on a light row: switch it the other way. Ignored while a change is still on its way.
static void toggle(int dev)
{
    if (!configured() || !H.d[dev].id[0] || busy()) return;
    nq = qi = 0;
    enqueue_put(dev, !(H.d[dev].known && H.d[dev].on));
    pump();
}
/// Dining + Living: both off if both are on, otherwise both on.
static void toggle_both(void)
{
    if (!configured() || busy()) return;
    bool both = H.d[D_DINING].known && H.d[D_DINING].on && H.d[D_LIVING].known && H.d[D_LIVING].on;
    nq = qi = 0;
    enqueue_put(D_DINING, !both);
    enqueue_put(D_LIVING, !both);
    pump();
}
static void refresh_now(void) { if (!busy()) { fails = 0; nextTry = 0; } }

static void on_frame(float dt)
{
    (void)dt;
    if (fig_now() - cfgAt > 2.0) read_config();          // a setting changed over USB is seen within 2 s
    if (!configured() || busy() || req >= 0) return;
    if (fig_now() >= nextTry) {
        if (fig_http_online()) start_round();
        else { nextTry = fig_now() + 10; if (!H.have) snprintf(status, sizeof status, "No Wi-Fi"); }
    }
}

// ===== the main screen: a list =====

enum { R_HEAD, R_BOTH, R_DINING, R_LIVING, R_KITCHEN, R_VACUUM, R_STATUS, R_N };
enum { U_HEAD, U_HOW, U_HOST, U_TOKEN, U_IDS, U_N };

static fig_list_t *L;
static fig_button_t rb[8];
static char sub[R_N][80];
static int builtVer = -1, ver;
static bool builtSetup;

static const char *onoff_word(int i)
{
    if (!H.d[i].id[0]) return "No device ID set";
    if (!H.d[i].known || !fresh()) return lastFailed || !H.have ? status : "Unknown";
    return H.d[i].on ? "On" : "Off";
}

static void build(void)
{
    if (!L) L = fig_list_alloc();
    if (!L) return;
    L->draw = NULL;
    if (!configured()) {
        rb[U_HEAD] = (fig_button_t){ .label = "Homey" };
        rb[U_HOW] = (fig_button_t){ .icon = -1, .label = "Set up over USB", .sub = "Plug into your Mac, then in Terminal:", .kind = FIG_BTN_PLAIN };
        rb[U_HOST] = (fig_button_t){ .icon = -1, .label = "homey/host", .sub = H.host[0] ? H.host : "Your Homey Pro's IP address", .kind = FIG_BTN_PLAIN };
        rb[U_TOKEN] = (fig_button_t){ .icon = -1, .label = "homey/token", .sub = H.token[0] ? "Set" : "A Homey API key", .kind = FIG_BTN_PLAIN };
        rb[U_IDS] = (fig_button_t){ .icon = -1, .label = "Device IDs", .sub = "homey/dining, living, kitchen, vacuum", .kind = FIG_BTN_PLAIN };
        L->n = U_N; L->draw = NULL;
        L->h[0] = FIG_LIST_HEADER_H; L->w[0] = FIG_LIST_HEADER_W; L->r0[0] = 0;
        for (int i = 1; i < U_N; i++) { L->w[i] = FIG_ROW_W; L->r0[i] = FIG_RADIUS_L; L->h[i] = (int16_t)fig_button_height(&rb[i], FIG_ROW_W); }
        fig_list_footer_off(L);
        builtSetup = true;
    } else {
        bool ok = fresh();
        rb[R_HEAD] = (fig_button_t){ .label = "Homey" };
        bool d = H.d[D_DINING].known && H.d[D_DINING].on, l = H.d[D_LIVING].known && H.d[D_LIVING].on;
        snprintf(sub[R_BOTH], sizeof sub[R_BOTH], "%s", !ok ? "Dining and living room" : d && l ? "Both on" : !d && !l ? "Both off" : "One on");
        rb[R_BOTH] = (fig_button_t){ .icon = FIG_ICON_LIGHTBULB, .label = "Dining + Living", .sub = sub[R_BOTH],
                                     .kind = ok && d && l ? FIG_BTN_FILLED : FIG_BTN_TONAL };
        const char *names[3] = { "Dining", "Living", "Kitchen" };
        for (int k = 0; k < 3; k++) {
            int i = R_DINING + k, dv = D_DINING + k;
            snprintf(sub[i], sizeof sub[i], "%s", onoff_word(dv));
            bool on = ok && H.d[dv].known && H.d[dv].on;
            rb[i] = (fig_button_t){ .icon = FIG_ICON_LIGHTBULB, .label = names[k], .sub = sub[i], .kind = on ? FIG_BTN_FILLED : FIG_BTN_CONTAINER,
                                    .trailing = on ? FIG_TRAIL_SWITCH_ON : FIG_TRAIL_SWITCH_OFF };
        }
        if (!H.d[D_VACUUM].id[0]) snprintf(sub[R_VACUUM], sizeof sub[R_VACUUM], "No device ID set");
        else if (!H.d[D_VACUUM].known || !ok) snprintf(sub[R_VACUUM], sizeof sub[R_VACUUM], "%s", lastFailed || !H.have ? status : "Unknown");
        else {
            char w[24];
            state_word(w, sizeof w, H.d[D_VACUUM].state[0] ? H.d[D_VACUUM].state : "Unknown");
            if (H.d[D_VACUUM].battery >= 0) snprintf(sub[R_VACUUM], sizeof sub[R_VACUUM], "%s \u00b7 %d%%", w, H.d[D_VACUUM].battery);
            else snprintf(sub[R_VACUUM], sizeof sub[R_VACUUM], "%s", w);
        }
        rb[R_VACUUM] = (fig_button_t){ .icon = FIG_ICON_DEVICES, .label = "Dreame", .sub = sub[R_VACUUM], .kind = FIG_BTN_PLAIN };
        if (busy()) snprintf(sub[R_STATUS], sizeof sub[R_STATUS], "Updating");
        else if (!H.have) snprintf(sub[R_STATUS], sizeof sub[R_STATUS], "%s", status);
        else {
            int m = (int)((fig_now() - H.fetchedAt) / 60.0);
            if (!ok) snprintf(sub[R_STATUS], sizeof sub[R_STATUS], "Out of date \u00b7 %s", status);
            else if (lastFailed) snprintf(sub[R_STATUS], sizeof sub[R_STATUS], "%s", status);
            else if (m < 1) snprintf(sub[R_STATUS], sizeof sub[R_STATUS], "Updated just now");
            else snprintf(sub[R_STATUS], sizeof sub[R_STATUS], "Updated %d min ago", m);
        }
        rb[R_STATUS] = (fig_button_t){ .icon = -1, .label = "Status", .sub = sub[R_STATUS], .kind = FIG_BTN_PLAIN,
                                       .sub_role = lastFailed || !ok ? 1 : 0 };
        L->n = R_N;
        L->h[0] = FIG_LIST_HEADER_H; L->w[0] = FIG_LIST_HEADER_W; L->r0[0] = 0;
        for (int i = 1; i < R_N; i++) { L->w[i] = FIG_ROW_W; L->r0[i] = FIG_RADIUS_L; L->h[i] = (int16_t)fig_button_height(&rb[i], FIG_ROW_W); }
        fig_list_footer(L, FIG_ICON_REFRESH, "Refresh", false);
        builtSetup = false;
    }
    fig_list_reset(L, FIG_LIST_PAD_TOP, FIG_LIST_PAD_BOTTOM, false);
}

static void item(fig_list_t *l, int i, const fig_xf_t *f, float a, float w, float h, float r, bool pressed)
{
    (void)l;
    if (i == 0) { fig_list_header(f, a, "Homey", w / 2, FIG_SPACE_XL); return; }
    fig_button_draw(f, a, &rb[i], 0, 0, w, h, r, 1, pressed);
}

static int state_key(void)
{
    int k = ver * 131 + busy() + 2 * fresh() + 4 * H.have + 8 * lastFailed + 16 * configured();
    for (int i = 0; i < NDEV; i++) k = k * 7 + H.d[i].known * 2 + H.d[i].on + H.d[i].battery * 3 + (int)H.d[i].state[0];
    k = k * 3 + (H.have ? (int)((fig_now() - H.fetchedAt) / 60.0) : 0);
    return k;
}

static void main_enter(void) { builtVer = -1; }
static void main_step(float dt)
{
    if (!L) L = fig_list_alloc();
    if (!L) return;
    L->draw = item;
    int k = state_key();
    if (k != builtVer) {
        bool end = L->sl.at_bottom;
        int before = L->n;
        bool wasSetup = builtSetup;
        build();
        L->draw = item;
        if (L->n != before || wasSetup != builtSetup) fig_list_reset(L, FIG_LIST_PAD_TOP, FIG_LIST_PAD_BOTTOM, end);
        builtVer = k;
    }
    fig_list_step(L, dt);
}
static void main_draw(const fig_xf_t *f, float a) { if (L) fig_list_draw(L, f, a); }
static void main_press(float x, float y, bool down) { if (L) fig_list_press(L, x, y, down); }
static void main_tap(float x, float y)
{
    if (!L || !configured()) return;
    int i = fig_list_hit(L, x, y);
    if (i == FIG_LIST_FOOTER) { fig_sfx(FIG_SFX_CLICK); refresh_now(); return; }
    if (i == R_BOTH) toggle_both();
    else if (i >= R_DINING && i <= R_KITCHEN) toggle(D_DINING + (i - R_DINING));
    else return;
    fig_sfx(FIG_SFX_CLICK);
    builtVer = -1;
}
static bool main_drag(int p, int axis, float dx, float dy, float v) { (void)dx; (void)v; return L ? fig_list_drag(L, p, axis, dy) : false; }
static const fig_screen_t MAIN = { .name = "homey", .app = &HOMEY_APP, .enter = main_enter, .step = main_step, .draw = main_draw,
                                   .press = main_press, .tap = main_tap, .drag = main_drag };

// ===== the tile =====

static void tile_draw(const fig_xf_t *f, float a)
{
    const fig_theme_t *th = fig_theme();
    char line[96];
    if (!configured()) {
        fig_icon(f, FIG_ICON_DEVICES, FIG_REF_C, 170, FIG_ICON_SIZE_L, th->onSurfaceVariant, a);
        fig_text_mid(&FIG_TYPE_TITLE_SMALL, "Setup via USB", f, FIG_REF_C, 232, th->onSurface, a);
        fig_text_mid(&FIG_TYPE_BODY_SMALL, "Set homey/host and homey/token", f, FIG_REF_C, 266, th->onSurfaceVariant, a);
        return;
    }
    bool ok = fresh();
    int n = 0, known = 0, total = 0;
    for (int i = 0; i < D_VACUUM; i++) if (H.d[i].id[0]) { total++; if (H.d[i].known) { known++; if (H.d[i].on) n++; } }
    if (ok && known) snprintf(line, sizeof line, "%d of %d", n, total);
    else snprintf(line, sizeof line, "--");
    fig_text_mid(&FIG_TYPE_NUMERAL_MEDIUM, line, f, FIG_REF_C, 168, ok && known ? th->onSurface : th->onSurfaceVariant, a);
    fig_text_mid(&FIG_TYPE_BODY_MEDIUM, n == 1 && ok && known ? "light on" : "lights on", f, FIG_REF_C, 214, th->onSurfaceVariant, a);
    if (H.d[D_VACUUM].id[0]) {
        if (ok && H.d[D_VACUUM].known) {
            char w[24];
            state_word(w, sizeof w, H.d[D_VACUUM].state[0] ? H.d[D_VACUUM].state : "Unknown");
            if (H.d[D_VACUUM].battery >= 0) snprintf(line, sizeof line, "Dreame: %s \u00b7 %d%%", w, H.d[D_VACUUM].battery);
            else snprintf(line, sizeof line, "Dreame: %s", w);
        } else snprintf(line, sizeof line, "Dreame: --");
        fig_text_mid(&FIG_TYPE_TITLE_SMALL, line, f, FIG_REF_C, 262, th->onSurface, a);
    }
    if (!ok || lastFailed) fig_text_mid(&FIG_TYPE_BODY_SMALL, busy() ? "Updating" : status, f, FIG_REF_C, 304, th->tertiary, a);
}
static void tile_tap(float x, float y) { (void)x; (void)y; fig_sfx(FIG_SFX_CLICK); fig_nav_open_from(FIG_REF_C, FIG_REF_C, 120); fig_nav_push(&MAIN, FIG_ENTER_PUSH); }
static const fig_tile_t TILE = { .draw = tile_draw, .tap = tile_tap };

// ===== the app =====

static void on_open(void)
{
    read_config();
    if (fig_nav_has(&MAIN)) fig_nav_jump(NULL);
    fig_nav_push(&MAIN, FIG_ENTER_PUSH);
    if (!fresh() && !busy()) nextTry = 0;
}
// the console (a developer's aid): homey refresh; homey reload (read the settings now)
static void cmd(const char *a, const char *rest)
{
    (void)rest;
    if (a && !strcmp(a, "refresh")) refresh_now();
    else if (a && !strcmp(a, "reload")) read_config();
}
static void on_start(void) { read_config(); fig_console_add("homey", cmd); }

const fig_app_t HOMEY_APP = {
    .id = "homey", .name = "Homey", .icon = FIG_ICON_DEVICES, .seed = 0x4C7DF0,
    .on_start = on_start, .on_frame = on_frame, .on_open = on_open, .tile = &TILE,
};
