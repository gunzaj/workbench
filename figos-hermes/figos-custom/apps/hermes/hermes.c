// Hermes: talk to the Hermes agent on the mini PC from the round screen, over figOS Link (fig_link.h).
//
//   hold to talk   hold a finger on the screen (or hold the top button): the talk bar comes down with the live voice
//                  meter; slide left onto × to cancel; let go to send. The recording (16 kHz mono, IMA ADPCM WAV, the
//                  same as Notes' voice notes) goes to the paired "hermes" host as a durable file hermes/voice, with
//                  meta {"id","ms","rate","codec":"ima-adpcm"}: it waits on flash if the mini PC is briefly away.
//   answer         the host sends back a durable message hermes/reply {"id","transcript","reply"[,"error"]}. The reply
//                  is shown in a scrollable text view under what was heard, and kept in fig_store, so the last
//                  exchange is still there after a restart.
//   not ready      not paired, not allowed, or the mini PC away: the OS's own Link status words and its fix (Pair,
//                  Allow, Retry) as the bottom EdgeButton.
//   tile           "Hermes", whether it's ready, and the start of the last reply; a tap opens the app.
#include "hermes.h"
#include "adpcm.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>

#include "cJSON.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "figos.h"

#define TAG "hermes"
#define TEXT_MAX 3900                     // transcript + reply kept (fig_store value ≤ 3968)
#define TRANSCRIPT_MAX 600
#define HOLD_S 0.35                       // a finger held this long on the screen starts talking
#define MOVE_PX 14.0f                     // a finger that moved this far before then is scrolling, not holding
#define REPLY_WAIT_S 240.0                // give up waiting for an answer after this

enum { ST_IDLE, ST_TALK, ST_SENDING, ST_THINKING };

static int state = ST_IDLE;
static bool talkingTop;                   // the talk was started with the top button
static fig_talkbar_t bar;
static uint64_t pendingMsg;               // the voice file waiting for the host
static char pendingId[24];
static double sentAt;
static unsigned seq;

// the last exchange
static char *transcript, *reply;          // PSRAM
static bool haveLast;
static char note[96];                     // a problem with the last exchange ("Didn't hear anything")
static double noteUntil;

static fig_textview_t *TV;
static fig_screen_t MAIN;
static bool tvDirty = true;
static fig_link_status_t lst;

// finger tracking for hold-to-talk on the text view
static bool fingerDown, fingerMoved, holdArmed;
static float downX, downY;
static double downAt;

static void *ps(size_t n) { return heap_caps_calloc(1, n, MALLOC_CAP_SPIRAM); }

static bool linked(void) { return fig_link_reachable(&HERMES_APP); }

static void set_note(const char *s, double secs)
{
    snprintf(note, sizeof note, "%s", s);
    noteUntil = secs > 0 ? fig_now() + secs : 0;
    tvDirty = true;
}

// ===== keeping the last exchange =====

static void save_last(void)
{
    cJSON *j = cJSON_CreateObject();
    if (!j) return;
    cJSON_AddStringToObject(j, "transcript", transcript ? transcript : "");
    cJSON_AddStringToObject(j, "reply", reply ? reply : "");
    char *s = cJSON_PrintUnformatted(j);
    if (s) {
        fig_err_t r = fig_store_put(&HERMES_APP, "last", s, (int)strlen(s));
        if (r != FIG_OK) ESP_LOGW(TAG, "last exchange not saved: %d", r);
        cJSON_free(s);
    }
    cJSON_Delete(j);
}

static void load_last(void)
{
    int len = 0;
    if (fig_store_get(&HERMES_APP, "last", NULL, 0, &len) != FIG_OK || len <= 0 || len > FIG_STORE_VALUE_MAX) return;
    char *buf = ps((size_t)len + 1);
    if (!buf) return;
    if (fig_store_get(&HERMES_APP, "last", buf, len + 1, &len) == FIG_OK) {
        buf[len] = 0;
        cJSON *j = cJSON_Parse(buf);
        const cJSON *t = j ? cJSON_GetObjectItem(j, "transcript") : NULL, *r = j ? cJSON_GetObjectItem(j, "reply") : NULL;
        if (cJSON_IsString(r) && r->valuestring[0]) {
            snprintf(transcript, TRANSCRIPT_MAX, "%s", cJSON_IsString(t) ? t->valuestring : "");
            snprintf(reply, TEXT_MAX, "%s", r->valuestring);
            haveLast = true;
        }
        if (j) cJSON_Delete(j);
    }
    heap_caps_free(buf);
}

/// The text view: what was heard as the title, the reply as the body.
static void fill_view(void)
{
    if (!TV) return;
    char *s = ps(TEXT_MAX + TRANSCRIPT_MAX + 64);
    if (!s) return;
    if (haveLast) {
        if (transcript[0]) snprintf(s, TEXT_MAX + TRANSCRIPT_MAX + 64, "\u201c%.590s\u201d\n%s", transcript, reply);
        else snprintf(s, TEXT_MAX + TRANSCRIPT_MAX + 64, "Hermes\n%s", reply);
    } else snprintf(s, TEXT_MAX + TRANSCRIPT_MAX + 64, "Hermes\nHold the screen or the top button to talk.");
    fig_textview_set(TV, s, (int)strlen(s));
    heap_caps_free(s);
    tvDirty = false;
}

// ===== talking =====

static void talk_start(bool top)
{
    if (state == ST_TALK) return;
    if (fig_permission(&HERMES_APP, FIG_PERM_MIC) != FIG_PERM_ALLOWED) {
        if (fig_permission(&HERMES_APP, FIG_PERM_MIC) == FIG_PERM_DENIED) set_note("Microphone off in Settings \u203a Apps", 3);
        else fig_permission_request(&HERMES_APP, FIG_PERM_MIC, NULL, NULL);
        return;
    }
    if (!fig_mic_start(&HERMES_APP)) { set_note("The microphone is busy", 2.5); return; }
    state = ST_TALK;
    talkingTop = top;
    fig_talkbar_begin(&bar);
    fig_sfx(FIG_SFX_START);
    note[0] = 0;
}

static uint8_t *encode(const int16_t *pcm, size_t n, size_t *sz)
{
    *sz = hermes_adpcm_wav_size(n);
    uint8_t *wav = heap_caps_malloc(*sz, MALLOC_CAP_SPIRAM);
    if (wav) hermes_adpcm_wav(pcm, n, FIG_MIC_RATE, wav);
    return wav;
}

static void talk_finish(bool cancel)
{
    if (state != ST_TALK) return;
    size_t n = 0;
    const int16_t *pcm = fig_mic_stop(&HERMES_APP, &n);
    fig_talkbar_end(&bar);
    state = ST_IDLE;
    if (cancel) { fig_sfx(FIG_SFX_FAILURE); set_note("Cancelled", 1.5); return; }
    if (!pcm || !n || !fig_mic_speech()) { fig_sfx(FIG_SFX_FAILURE); set_note("Didn't hear anything", 2.5); return; }

    size_t sz = 0;
    uint8_t *wav = encode(pcm, n, &sz);
    if (!wav) { set_note("Not enough memory", 2.5); return; }
    seq = (seq + 1) & 0xFF;
    snprintf(pendingId, sizeof pendingId, "h%08x%02x", (unsigned)(fig_now() * 1000), seq);
    char meta[160];
    int ml = snprintf(meta, sizeof meta, "{\"id\":\"%s\",\"ms\":%u,\"rate\":%d,\"codec\":\"ima-adpcm\"}",
                      pendingId, (unsigned)(n * 1000 / FIG_MIC_RATE), FIG_MIC_RATE);
    uint64_t mid = 0;
    fig_err_t r = fig_link_send_file(&HERMES_APP, "hermes/voice", meta, ml, wav, (int)sz,
                                     &(fig_link_send_t){ .flags = FIG_LINK_QUEUE, .ttl_s = 600 }, &mid);
    heap_caps_free(wav);
    if (r != FIG_OK) {
        ESP_LOGW(TAG, "voice not queued: %d", r);
        fig_sfx(FIG_SFX_FAILURE);
        set_note(r == FIG_ERR_NO_HOST ? "Pair the mini PC in Settings \u203a Connected devices" :
                 r == FIG_ERR_DENIED ? "Hermes isn't allowed on the mini PC" : "Couldn't send the recording", 4);
        return;
    }
    pendingMsg = mid;
    sentAt = fig_now();
    state = ST_SENDING;
    fig_sfx(FIG_SFX_SUCCESS);
    tvDirty = true;
}

// ===== Link =====

static void take_reply(const fig_link_msg_t *m)
{
    cJSON *j = cJSON_ParseWithLength(m->body, (size_t)m->len);
    if (!j) { ESP_LOGW(TAG, "reply isn't JSON"); return; }
    const cJSON *id = cJSON_GetObjectItem(j, "id");
    const cJSON *t = cJSON_GetObjectItem(j, "transcript"), *r = cJSON_GetObjectItem(j, "reply"), *er = cJSON_GetObjectItem(j, "error");
    bool mine = state == ST_IDLE || !cJSON_IsString(id) || !pendingId[0] || !strcmp(id->valuestring, pendingId);
    if (!mine) { ESP_LOGI(TAG, "reply for an older question ignored"); cJSON_Delete(j); return; }
    snprintf(transcript, TRANSCRIPT_MAX, "%s", cJSON_IsString(t) ? t->valuestring : "");
    if (cJSON_IsString(r) && r->valuestring[0]) snprintf(reply, TEXT_MAX, "%s", r->valuestring);
    else if (cJSON_IsString(er)) snprintf(reply, TEXT_MAX, "%s", er->valuestring);
    else snprintf(reply, TEXT_MAX, "(no reply)");
    haveLast = true;
    state = ST_IDLE;
    pendingMsg = 0;
    note[0] = 0;
    save_last();
    tvDirty = true;
    fig_sfx(cJSON_IsString(er) && !(cJSON_IsString(r) && r->valuestring[0]) ? FIG_SFX_FAILURE : FIG_SFX_NOTIFY);
    cJSON_Delete(j);
}

static void on_link(const fig_link_event_t *e, void *ctx)
{
    (void)ctx;
    if (e->kind == FIG_LINK_EV_MESSAGE && e->msg && !strcmp(e->msg->path, "hermes/reply")) { take_reply(e->msg); return; }
    if ((e->kind == FIG_LINK_EV_SENT || e->kind == FIG_LINK_EV_EXPIRED) && e->msg && pendingMsg && e->msg->msg_id == pendingMsg) {
        if (e->kind == FIG_LINK_EV_SENT && e->status == 0) {
            if (state == ST_SENDING) { state = ST_THINKING; sentAt = fig_now(); }
        } else if (state == ST_SENDING || state == ST_THINKING) {
            state = ST_IDLE;
            pendingMsg = 0;
            fig_sfx(FIG_SFX_FAILURE);
            set_note(e->status == FIG_ERR_DENIED ? "Hermes isn't allowed on the mini PC" : "The mini PC didn't take the recording", 5);
        }
        tvDirty = true;
        return;
    }
    if (e->kind == FIG_LINK_EV_REACH || e->kind == FIG_LINK_EV_GRANTS) tvDirty = true;
}

static fig_err_t on_durable(const fig_link_msg_t *m, void *ctx)
{
    (void)ctx;
    if (strcmp(m->path, "hermes/reply")) return FIG_ERR_ARG;
    if (!transcript || !reply) return FIG_ERR_BUSY;
    take_reply(m);
    return FIG_OK;
}

// ===== the screen =====

/// The OS's Link status words say "Mac"; this host is the Linux mini PC, so say so.
static void mac_to_mini_pc(char *s, size_t cap)
{
    char out[200];
    size_t o = 0;
    for (size_t i = 0; s[i] && o + 1 < sizeof out;) {
        bool word = strncmp(s + i, "Mac", 3) == 0 && (i == 0 || !isalnum((unsigned char)s[i - 1])) &&
                    !isalnum((unsigned char)s[i + 3]);
        if (word) {
            for (const char *r = "mini PC"; *r && o + 1 < sizeof out; r++) out[o++] = *r;
            i += 3;
        } else out[o++] = s[i++];
    }
    out[o] = 0;
    snprintf(s, cap, "%s", out);
}
static void say_mini_pc(void)
{
    if (lst.state == FIG_LINK_ST_NO_HOST) {
        snprintf(lst.title, sizeof lst.title, "Pair the mini PC");
        snprintf(lst.body, sizeof lst.body, "Start the Hermes bridge on the mini PC, then tap Pair.");
        return;
    }
    mac_to_mini_pc(lst.title, sizeof lst.title);
    mac_to_mini_pc(lst.body, sizeof lst.body);
}

static bool problem(void)
{
    fig_link_status(&HERMES_APP, 0, &lst);
    say_mini_pc();
    return lst.state != FIG_LINK_ST_CONNECTED && lst.state != FIG_LINK_ST_CONNECTING;
}
/// Nothing to read yet and Link isn't ready: the OS's status screen with its fix.
static bool status_screen(void) { return !haveLast && state == ST_IDLE && problem(); }

static const char *wait_word(void)
{
    if (state == ST_SENDING) return linked() ? "Sending\u2026" : "Waiting for the mini PC\u2026";
    if (state == ST_THINKING) return "Thinking\u2026";
    return NULL;
}

static void main_enter(void) { tvDirty = true; }
static void main_step(float dt)
{
    fig_talkbar_step(&bar, dt);
    if (TV) fig_textview_step(TV, dt);
    if (fingerDown && holdArmed && state != ST_TALK && fig_now() - downAt >= HOLD_S) {
        holdArmed = false;
        if (TV) fig_textview_touch(TV, false, downX, downY, fig_now());   // the view lets the touch go
        talk_start(false);
    }
    if (state == ST_TALK) {
        if (!fig_mic_live()) { state = ST_IDLE; fig_talkbar_end(&bar); set_note("Recording stopped", 2); }
        else if (fig_mic_seconds() >= 29.5f) talk_finish(false);          // the mic service's 30 s limit
    }
    if ((state == ST_SENDING || state == ST_THINKING) && fig_now() - sentAt > REPLY_WAIT_S) {
        state = ST_IDLE;
        pendingMsg = 0;
        set_note("No answer from Hermes", 6);
    }
    if (note[0] && noteUntil > 0 && fig_now() > noteUntil) { note[0] = 0; tvDirty = true; }
    if (tvDirty && state != ST_TALK) fill_view();
    if (TV) MAIN.swipe = fig_textview_swipe(TV);
}

static void main_draw(const fig_xf_t *f, float a)
{
    const fig_theme_t *th = fig_theme();
    if (status_screen()) { fig_link_status_draw(f, a, &lst, 150); return; }
    if (TV) fig_textview_draw(TV, f, a);
    // status line under the text, above the bottom band
    const char *w = wait_word();
    if (state != ST_TALK && !fig_talkbar_visible(&bar)) {
        if (w) fig_text_mid(&FIG_TYPE_TITLE_SMALL, w, f, FIG_REF_C, 344, th->onSurface, a);
        else if (note[0]) fig_text_mid(&FIG_TYPE_BODY_SMALL, note, f, FIG_REF_C, 344, th->tertiary, a);
        else if (problem() && haveLast) fig_text_mid(&FIG_TYPE_BODY_SMALL, "Mini PC offline", f, FIG_REF_C, 344, th->tertiary, a);
    }
}

static void main_moving(const fig_xf_t *f, float a)
{
    const fig_theme_t *th = fig_theme();
    if (status_screen()) { fig_link_status_moving(f, a, &lst, 150); return; }
    if (fig_talkbar_visible(&bar)) {
        fig_talkbar_draw(&bar, f, a, th, state == ST_TALK ? fig_mic_level() : 0, fig_now());
        return;
    }
    if (TV && !fig_talkbar_visible(&bar)) fig_textview_draw_moving(TV, f, a);
}
static bool main_box(int b[4])
{
    if (status_screen()) return fig_link_status_box(&lst, 150, b);
    if (fig_talkbar_visible(&bar)) { b[0] = 40; b[1] = 20; b[2] = 426; b[3] = 200; return true; }
    return TV && fig_textview_moving_box(TV, b);
}

static void main_raw(bool on, float x, float y, double t)
{
    if (status_screen()) return;
    if (on && !fingerDown) {                       // the finger lands
        fingerDown = true; fingerMoved = false; downX = x; downY = y; downAt = fig_now();
        holdArmed = state == ST_IDLE;
        if (state == ST_TALK && fig_talkbar_hit_cancel(&bar, x, y)) { talk_finish(true); fingerDown = false; return; }
        if (TV) fig_textview_touch(TV, true, x, y, t);
        return;
    }
    if (on) {                                      // the finger moves
        if (state == ST_TALK && !talkingTop) { fig_talkbar_slide(&bar, x - downX); return; }
        if (fabsf(x - downX) > MOVE_PX || fabsf(y - downY) > MOVE_PX) { fingerMoved = true; holdArmed = false; }
        if (TV) fig_textview_touch(TV, true, x, y, t);
        return;
    }
    // the finger lifts (or the OS took the gesture)
    bool wasDown = fingerDown;
    fingerDown = false;
    holdArmed = false;
    if (!wasDown) return;
    if (state == ST_TALK && !talkingTop) { talk_finish(fig_talkbar_cancel_armed(&bar)); return; }
    if (TV) fig_textview_touch(TV, false, x, y, t);
}

static bool top_hold(int ev)
{
    if (ev == FIG_HOLD_DOWN) { if (state == ST_IDLE) talk_start(true); return true; }
    if (ev == FIG_HOLD_UP && state == ST_TALK && talkingTop) { talk_finish(false); return true; }
    return true;
}

static const char *main_edge(int *icon, bool *tonal)
{
    *icon = -1; *tonal = false;
    if (status_screen()) return lst.action;
    return NULL;
}
static void main_edge_tap(void) { if (status_screen()) fig_link_status_act(&HERMES_APP, &lst, NULL, NULL); }

static fig_screen_t MAIN = { .name = "hermes", .app = &HERMES_APP, .enter = main_enter, .step = main_step, .draw = main_draw,
                             .draw_moving = main_moving, .moving_box = main_box, .raw = main_raw, .top_hold = top_hold,
                             .edge_action = main_edge, .edge_tap = main_edge_tap };

// ===== the tile =====

static void tile_draw(const fig_xf_t *f, float a)
{
    const fig_theme_t *th = fig_theme();
    fig_link_status(&HERMES_APP, 0, &lst);
    say_mini_pc();
    const char *st = state == ST_TALK ? "Listening\u2026" : wait_word() ? wait_word() :
                     lst.state == FIG_LINK_ST_CONNECTED ? "Ready" :
                     lst.state == FIG_LINK_ST_NO_HOST ? "Pair the mini PC in Settings" :
                     lst.state == FIG_LINK_ST_DENIED ? "Not allowed yet" : "Mini PC offline";
    fig_icon(f, FIG_ICON_MIC, FIG_REF_C, 150, FIG_ICON_SIZE_L, lst.state == FIG_LINK_ST_CONNECTED ? th->primary : th->onSurfaceVariant, a);
    fig_text_mid(&FIG_TYPE_TITLE_SMALL, st, f, FIG_REF_C, 196, th->onSurface, a);
    if (haveLast) {
        const fig_text_layer_t *l = fig_text_layer(&FIG_TYPE_BODY_SMALL, reply, 320, 3, FIG_TEXT_CENTER);
        if (l) fig_layer(l, f, FIG_REF_C - l->box_w / 2, 222, th->onSurfaceVariant, a);
    } else fig_text_mid(&FIG_TYPE_BODY_SMALL, "Hold to talk", f, FIG_REF_C, 236, th->onSurfaceVariant, a);
}
static void tile_tap(float x, float y) { (void)x; (void)y; fig_sfx(FIG_SFX_CLICK); fig_nav_open_from(FIG_REF_C, FIG_REF_C, 120); fig_nav_push(&MAIN, FIG_ENTER_PUSH); }
static const fig_tile_t TILE = { .draw = tile_draw, .tap = tile_tap };

// ===== the app =====

static void on_open(void)
{
    if (fig_nav_has(&MAIN)) fig_nav_jump(NULL);
    fig_nav_push(&MAIN, FIG_ENTER_PUSH);
}

static void on_start(void)
{
    transcript = ps(TRANSCRIPT_MAX);
    reply = ps(TEXT_MAX);
    TV = fig_textview_alloc(&HERMES_APP);
    if (TV) { TV->editable = false; TV->title_first_line = true; }
    fig_link_register(&HERMES_APP, &(fig_link_app_t){ .on_event = on_link, .on_durable = on_durable, .version = 1, .outbox_bytes = 256 * 1024 });
    if (transcript && reply) load_last();
    tvDirty = true;
}

const fig_app_t HERMES_APP = {
    .id = "hermes", .name = "Hermes", .icon = FIG_ICON_MIC, .seed = 0x7C6BF2,
    .on_start = on_start, .on_open = on_open, .tile = &TILE,
};
