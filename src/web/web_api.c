#include "web_api.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "FreeRTOS.h"
#include "task.h"

#include "audio_out.h"
#include "clock_cal.h"
#include "fmt.h"
#include "net.h"
#include "opus_rx.h"
#include "prof.h"
#include "ptp.h"
#include "rtp_session.h"

#define U(x) ((unsigned long)(x))
#define JSON "application/json"

/* ---------------------------------------------------------------- output */

typedef struct {
    char  *buf;
    size_t len;
    bool   overflow;
} text_t;

static void __attribute__((format(printf, 2, 3))) put(text_t *t, const char *fmt, ...)
{
    size_t room = WEB_BODY_SIZE - t->len;
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(t->buf + t->len, room, fmt, ap);
    va_end(ap);
    if (n < 0 || (size_t)n >= room) {
        t->overflow = true;
        return;
    }
    t->len += (size_t)n;
}

void web_api_error(int status, const char *text, uint8_t *buf, web_response_t *rsp)
{
    int n = snprintf((char *)buf, WEB_BODY_SIZE, "{\"error\":\"%s\"}", text);
    *rsp = (web_response_t){ .status = status, .type = JSON, .body = buf, .len = (size_t)n };
}

/* ----------------------------------------------------------------- state */

static void put_channel(text_t *t, uint32_t ch)
{
    static const char *const modes[] = { "off", "unicast", "multicast" };
    jb_snapshot_t s;
    rtp_session_t r;
    audio_get(ch, &s, false);
    rtp_session_get(ch, &r);

    put(t, "{\"mode\":\"%s\",\"group\":\"%s\",\"port\":%u", modes[r.mode],
        ip_str(ip4_addr_get_u32(&r.group)).s, r.port);
    put(t, ",\"active\":%u,\"tone\":%u,\"locked\":%u", s.active, s.tone, s.tracking);
    put(t, ",\"from\":\"%s:%u\",\"ssrc\":\"%08lx\",\"pt\":%u", ip_str(ip4_addr_get_u32(&r.src_ip)).s,
        r.src_port, U(s.ssrc), s.payload_type);
    put(t, ",\"volume\":%lu,\"latency_us\":%s", U(audio_get_volume(ch)),
        fix(SAMPLES_TO_US(s.latency_cfg), 0).s);
    put(t, ",\"margin_min_us\":%s", fix(SAMPLES_TO_US(s.margin_min), 0).s);
    put(t, ",\"codec\":\"%s\"", audio_codec_name(audio_get_codec(ch)));
#if OPUS_ENABLED
    if (audio_get_codec(ch) == CODEC_OPUS) {
        opus_stats_t o;
        opus_rx_get(ch, &o);
        put(t, ",\"opus\":{\"decoded\":%lu,\"hidden\":%lu,\"fec\":%lu,\"too_late\":%lu",
            U(o.decoded), U(o.hidden), U(o.fec), U(o.too_late));
        put(t, ",\"errors\":%lu,\"overflow\":%lu}", U(o.errors), U(o.overflow));
    }
#endif
    if (s.active) { /* meaningless without a stream */
        put(t, ",\"decode_us\":%s", fix(SAMPLES_TO_US(s.decode_len), 0).s);
        put(t, ",\"packet_us\":%s", fix(SAMPLES_TO_US(s.packet_len), 0).s);
        put(t, ",\"now_us\":%s", fix(SAMPLES_TO_US(s.latency), 1).s);
        put(t, ",\"margin_us\":[%s", fix(SAMPLES_TO_US(s.margin_f), 1).s);
        put(t, ",%s", fix(SAMPLES_TO_US(s.margin_lo), 1).s);
        put(t, ",%s]", fix(SAMPLES_TO_US(s.margin_hi), 1).s);
        put(t, ",\"jitter_us\":%s", fix(SAMPLES_TO_US(s.jitter), 1).s);
        put(t, ",\"ppm\":%s", fix(s.ppm, 2).s);
        put(t, ",\"ptp\":%u,\"ptp_seen\":%u", s.on_media, s.media_seen);
        put(t, ",\"ptp_error_us\":%s", fix(SAMPLES_TO_US(s.phase), 1).s);
        put(t, ",\"ptp_margin\":%ld", (long)s.media_lead); /* samples */
    }
    put(t, ",\"ts_offset\":%lu", U(audio_get_media_offset(ch)));
    put(t, ",\"datagrams\":%lu,\"invalid\":%lu,\"filtered\":%lu", U(r.datagrams), U(r.invalid),
        U(r.filtered));
    put(t, ",\"packets\":%lu,\"malformed\":%lu,\"lost\":%lu,\"reordered\":%lu,\"late\":%lu",
        U(s.stats.packets), U(s.stats.malformed), U(s.stats.lost), U(s.stats.reordered),
        U(s.stats.late));
    put(t, ",\"concealed\":%lu,\"gaps\":%lu,\"resyncs\":%lu,\"underruns\":%lu}",
        U(s.stats.concealed), U(s.stats.gaps), U(s.stats.resyncs), U(s.stats.underruns));
}

#if PTP_ENABLED
static void put_ptp(text_t *t)
{
    ptp_status_t p;
    ptp_get(&p);
    put(t, ",\"ptp\":{\"on\":%u,\"domain\":%u,\"state\":\"%s\",\"locked\":%u", p.enabled, p.domain,
        ptp_state_name(&p), p.locked);
    if (p.has_master) {
        put(t, ",\"master\":\"%s\",\"master_ip\":\"%s\"", clock_id_str(p.master).s,
            ip_str(p.master_ip).s);
        put(t, ",\"grandmaster\":\"%s\"", clock_id_str(p.grandmaster).s);
        put(t, ",\"offset_us\":%s", fix(p.offset_ns / 1e3f, 2).s);
        put(t, ",\"noise_us\":%s", fix(p.noise_ns / 1e3f, 2).s);
        put(t, ",\"delay_us\":%s", fix(p.delay_ns / 1e3f, 2).s);
        put(t, ",\"ppm\":%s", fix(p.ppb / 1e3f, 3).s);
    }
    put(t, ",\"syncs\":%lu,\"spikes\":%lu,\"steps\":%lu}", U(p.stats.syncs), U(p.stats.spikes),
        U(p.stats.steps));
}
#endif

static void get_state(uint8_t *buf, web_response_t *rsp)
{
    static const char *const stages[PROF_COUNT] = { "irq", "lwip", "rtp", "tick", "decode", "hide",
                                                     "web" };
    const float us = 1e6f / (float)CPU_HZ;
    text_t t = { .buf = (char *)buf };

    eth_link_t link;
    net_get_link(&link);
    const struct netif *n = net_if();
    const eth_stats_t   e = g_eth_stats;

    put(&t, "{\"name\":\"%s\",\"ip\":\"%s\",\"dhcp\":%u", APP_HOSTNAME,
        ip_str(ip4_addr_get_u32(netif_ip4_addr(n))).s, net_is_dhcp());
    put(&t, ",\"mbps\":%lu,\"uptime\":%lu", U(link.up ? link.mbps : 0u),
        U(xTaskGetTickCount() / configTICK_RATE_HZ));
    /* Free running 32-bit counters: the page computes the load from two states */
    put(&t, ",\"run_us\":%lu,\"idle_us\":%lu", U(portGET_RUN_TIME_COUNTER_VALUE()),
        U(ulTaskGetIdleRunTimeCounter()));
    put(&t, ",\"heap\":%lu,\"clock_ppm\":%s", U(xPortGetMinimumEverFreeHeapSize()),
        fix(clock_cal_ppm(), 1).s);
    put(&t, ",\"eth\":{\"rx\":%lu,\"errors\":%lu,\"starved\":%lu,\"tx\":%lu,\"dropped\":%lu}",
        U(e.rx_frames), U(e.rx_errors), U(e.rx_starved), U(e.tx_frames), U(e.tx_dropped));
    put(&t, ",\"prof\":{");
    for (unsigned i = 0; i < PROF_COUNT; i++) {
        const prof_stat_t p = g_prof[i];
        put(&t, "%s\"%s\":[%s", i ? "," : "", stages[i], fix((float)p.avg_q4 / 16.0f * us, 2).s);
        put(&t, ",%s]", fix((float)p.max * us, 2).s);
    }
    put(&t, "}");
#if PTP_ENABLED
    put_ptp(&t);
#endif
    put(&t, ",\"ch\":[");
    for (uint32_t ch = 0; ch < AUDIO_CHANNELS; ch++) {
        put(&t, "%s", ch ? "," : "");
        put_channel(&t, ch);
    }
    put(&t, "]}");

    if (t.overflow) {
        web_api_error(500, "state too long", buf, rsp);
        return;
    }
    *rsp = (web_response_t){ .status = 200, .type = JSON, .body = buf, .len = t.len };
}

/* ------------------------------------------------------------ parameters */

typedef struct { const char *s; size_t len; } params_t;

/* 1: valid, 0: absent, -1: invalid */
static int param_u32(const params_t *p, const char *name, uint32_t min, uint32_t max, uint32_t *value)
{
    char text[12];
    char *end;
    if (!http_param(p->s, p->len, name, text, sizeof(text))) {
        return 0;
    }
    if (text[0] < '0' || text[0] > '9') {
        return -1;
    }
    unsigned long v = strtoul(text, &end, 10);
    if (*end != '\0' || v < min || v > max) {
        return -1;
    }
    *value = v;
    return 1;
}

static bool param_channel(const params_t *p, uint32_t *ch)
{
    if (param_u32(p, "ch", 1, AUDIO_CHANNELS, ch) != 1) {
        return false;
    }
    (*ch)--;
    return true;
}

/*
 * Samples as sent to the DAC, 16-bit little endian, then one byte for each of them:
 * 1 if it was concealed. Takes the duration of the samples.
 */
static void get_scope(const params_t *p, uint8_t *buf, web_response_t *rsp)
{
    uint32_t ch, n = WEB_SCOPE_SAMPLES;
    if (!param_channel(p, &ch) || param_u32(p, "n", 1, WEB_SCOPE_SAMPLES, &n) < 0) {
        web_api_error(400, "invalid parameter", buf, rsp);
        return;
    }
    if (!audio_capture(ch, (int16_t *)(void *)buf, buf + 2u * n, n)) {
        web_api_error(503, "capture overrun", buf, rsp);
        return;
    }
    *rsp = (web_response_t){
        .status = 200, .type = "application/octet-stream", .body = buf, .len = 3u * n
    };
}

/* -------------------------------------------------------------- settings */
/* These return NULL, or the reason of the refusal */

static const char *set_rtp(const params_t *p)
{
    char     mode[12], text[16];
    uint32_t ch, port;
    if (!param_channel(p, &ch)) {
        return "invalid channel";
    }
    if (!http_param(p->s, p->len, "mode", mode, sizeof(mode))) {
        return "invalid mode";
    }
    if (strcmp(mode, "off") == 0) {
        rtp_session_stop(ch);
        return NULL;
    }
    port = RTP_DEFAULT_PORT(ch);
    if (param_u32(p, "port", 1, 65535, &port) < 0) {
        return "invalid port";
    }
    if (strcmp(mode, "unicast") == 0) {
        return rtp_session_unicast(ch, (uint16_t)port) ? NULL : "refused by the network stack";
    }
    if (strcmp(mode, "multicast") == 0) {
        ip4_addr_t group;
        if (!http_param(p->s, p->len, "group", text, sizeof(text)) || !ip4addr_aton(text, &group) ||
            !ip4_addr_ismulticast(&group)) {
            return "the group must be in 224.0.0.0 .. 239.255.255.255";
        }
        return rtp_session_multicast(ch, &group, (uint16_t)port) ? NULL
                                                                  : "refused by the network stack";
    }
    return "invalid mode";
}

static const char *set_audio(const params_t *p)
{
    uint32_t ch, volume, latency, margin, tone;
    char     name[8];
    codec_t  codec;
    if (!param_channel(p, &ch)) {
        return "invalid channel";
    }
    /* Check everything before any change */
    int has_volume  = param_u32(p, "volume", 0, 100, &volume);
    int has_latency = param_u32(p, "latency", 250, AUDIO_LATENCY_MAX_US, &latency);
    int has_margin  = param_u32(p, "margin", 0, AUDIO_MARGIN_MAX_US, &margin);
    int has_tone    = param_u32(p, "tone", 0, AUDIO_FS_HZ / 2u, &tone);
    bool has_codec  = http_param(p->s, p->len, "codec", name, sizeof(name));
    if (has_codec && !audio_codec_parse(name, &codec)) {
        return "codec: l16 or opus";
    }
    if (has_volume < 0) {
        return "volume: 0 to 100 %";
    }
    if (has_latency < 0) {
        return "latency: 250 to 100000 us";
    }
    if (has_margin < 0) {
        return "minimum margin: 0 to 50000 us";
    }
    if (has_tone < 0) {
        return "tone: 0 to 24000 Hz";
    }
    if (has_codec && !audio_set_codec(ch, codec)) {
        return "opus is not in this build";
    }
    if (has_volume) {
        audio_set_volume(ch, volume);
    }
    if (has_latency || has_margin) {
        jb_snapshot_t s;
        audio_get(ch, &s, false);
        audio_set_latency(ch, has_latency ? US_TO_SAMPLES(latency) : s.latency_cfg,
                          has_margin ? US_TO_SAMPLES(margin) : s.margin_min);
    }
    if (has_tone) {
        audio_set_tone(ch, tone);
    }
    return NULL;
}

#if PTP_ENABLED
static const char *set_ptp(const params_t *p)
{
    uint32_t ch, on, domain, offset;
    int has_on     = param_u32(p, "on", 0, 1, &on);
    int has_domain = param_u32(p, "domain", 0, 127, &domain);
    int has_offset = param_u32(p, "ts_offset", 0, 0xFFFFFFFFu, &offset);
    if (has_on < 0) {
        return "on: 0 or 1";
    }
    if (has_domain < 0) {
        return "domain: 0 to 127";
    }
    if (has_offset < 0) {
        return "timestamp offset: 0 to 4294967295";
    }
    if (has_offset && !param_channel(p, &ch)) {
        return "invalid channel";
    }
    if (has_offset) {
        audio_set_media_offset(ch, offset);
    }
    if (has_domain) {
        ptp_set_domain((uint8_t)domain);
    }
    if (has_on && !ptp_enable(on != 0u)) {
        return "refused by the network stack";
    }
    return NULL;
}
#endif

static const char *reset_stats(const params_t *p)
{
    (void)p;
    audio_reset_stats();
    rtp_session_reset_counters();
#if PTP_ENABLED
    ptp_reset_stats();
#endif
    memset(&g_eth_stats, 0, sizeof(g_eth_stats));
    memset(g_prof, 0, sizeof(g_prof));
    return NULL;
}

/* --------------------------------------------------------------- routing */

void web_api_handle(const http_request_t *req, uint8_t *buf, web_response_t *rsp)
{
    static const struct {
        const char *path;
        const char *(*set)(const params_t *p);
    } posts[] = {
        { "/api/rtp", set_rtp },
        { "/api/audio", set_audio },
#if PTP_ENABLED
        { "/api/ptp", set_ptp },
#endif
        { "/api/stats/reset", reset_stats },
    };

    if (req->method == HTTP_GET) {
        if (strcmp(req->path, "/") == 0) {
            *rsp = (web_response_t){ .status = 200, .type = "text/html; charset=utf-8",
                                     .body = web_page, .len = (size_t)(web_page_end - web_page),
                                     .gzip = true };
        } else if (strcmp(req->path, "/api/state") == 0) {
            get_state(buf, rsp);
        } else if (strcmp(req->path, "/api/scope") == 0) {
            const params_t p = { req->query, strlen(req->query) };
            get_scope(&p, buf, rsp);
        } else {
            web_api_error(404, "not found", buf, rsp);
        }
        return;
    }
    if (req->method != HTTP_POST) {
        web_api_error(405, "method not allowed", buf, rsp);
        return;
    }
    for (size_t i = 0; i < sizeof(posts) / sizeof(posts[0]); i++) {
        if (strcmp(req->path, posts[i].path) != 0) {
            continue;
        }
        /*
         * A page of another site can make the browser send a simple POST here, but
         * not with a custom header: that needs our agreement (CORS), never given.
         */
        if (!req->trusted) {
            web_api_error(403, "X-RTP-DAC header required", buf, rsp);
            return;
        }
        const params_t p = { req->body, req->body_len };
        const char *error = posts[i].set(&p);
        if (error != NULL) {
            web_api_error(400, error, buf, rsp);
        } else {
            *rsp = (web_response_t){ .status = 200, .type = JSON, .body = "{}", .len = 2 };
        }
        return;
    }
    web_api_error(404, "not found", buf, rsp);
}
