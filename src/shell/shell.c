#include "shell.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "FreeRTOS.h"
#include "task.h"

#include "embedded_cli.h"

#include "app_config.h"
#include "audio_out.h"
#include "board.h"
#include "clock_cal.h"
#include "console.h"
#include "evlog.h"
#include "fmt.h"
#include "net.h"
#include "opus_rx.h"
#include "prof.h"
#include "ptp.h"
#include "rtp_session.h"
#include "scope.h"

#define CLI_BUFFER_SIZE 2048u
#define MAX_TASKS       12u
#define MAP_CHARS       24u /* buffer gauge, 4 samples per character */
#define KEY_CTRL_C      0x03

static EmbeddedCli *s_cli;
static CLI_UINT     s_cli_buffer[BYTES_TO_CLI_UINTS(CLI_BUFFER_SIZE)];

static uint32_t s_watch_ms; /* 0: off */
static uint32_t s_watch_lines;
static bool     s_watch_first; /* no previous counters to compare with */
static bool     s_log_live = true;
static uint32_t s_log_cursor;

/* ---------------------------------------------------------------- output */

static void __attribute__((format(printf, 1, 2))) out(const char *fmt, ...)
{
    char line[200];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(line, sizeof(line), fmt, ap);
    va_end(ap);
    if (n > 0) {
        console_write(line, (size_t)n < sizeof(line) ? (size_t)n : sizeof(line) - 1u);
    }
}

#define U(x) ((unsigned long)(x))

/* ------------------------------------------------------------- arguments */

static const char *arg(char *args, uint16_t pos)
{
    const char *t = embeddedCliGetToken(args, pos);
    return t != NULL ? t : "";
}

static bool parse_u32(const char *s, uint32_t max, uint32_t *value)
{
    char *end;
    if (*s < '0' || *s > '9') {
        return false;
    }
    unsigned long v = strtoul(s, &end, 10);
    if (*end != '\0' || v > max) {
        return false;
    }
    *value = v;
    return true;
}

/*
 * Optional channel number (1 or 2) before the other arguments. Returns the
 * channel from 0, or -1 without number; *pos is the next argument.
 */
static int take_channel(char *args, uint16_t *pos)
{
    const char *a = arg(args, 1);
    bool given = a[0] >= '1' && a[0] < (char)('1' + AUDIO_CHANNELS) && a[1] == '\0';
    *pos = given ? 2 : 1;
    return given ? a[0] - '1' : -1;
}

/* Optional port argument */
static bool parse_port(uint32_t ch, const char *s, uint16_t *port)
{
    uint32_t v = RTP_DEFAULT_PORT(ch);
    if (*s != '\0' && (!parse_u32(s, 65535u, &v) || v == 0u)) {
        return false;
    }
    *port = (uint16_t)v;
    return true;
}

/* ---------------------------------------------------------------- events */

static void format_event(const ev_t *e, char *buf, size_t size)
{
    int n = snprintf(buf, size, "[%6lu.%06lu] ", U(e->time_us / 1000000u), U(e->time_us % 1000000u));
    buf += n;
    size -= (size_t)n;
    if (e->channel != 0u) {
        n = snprintf(buf, size, "ch%u ", e->channel);
        buf += n;
        size -= (size_t)n;
    }
    switch ((ev_id_t)e->id) {
    case EV_BOOT:
        snprintf(buf, size, "boot, CPU %lu MHz", U(CPU_HZ / 1000000u));
        break;
    case EV_CLOCK_CAL:
        snprintf(buf, size, "board clock measured, error %ld ppm", (long)(int32_t)e->a);
        break;
    case EV_ETH_INIT:
        snprintf(buf, size, e->a == 0u ? "ethernet ready" : "ethernet init FAILED (step %lu)", U(e->a));
        break;
    case EV_LINK_UP:
        snprintf(buf, size, "link up, %lu Mbit/s %s duplex", U(e->a), e->b ? "full" : "half");
        break;
    case EV_LINK_DOWN:
        snprintf(buf, size, "link down");
        break;
    case EV_IP_ADDR:
        snprintf(buf, size, "address %s", ip_str(e->a).s);
        break;
    case EV_RTP_LISTEN:
        snprintf(buf, size, "rtp listening on %s:%lu", e->a ? ip_str(e->a).s : "unicast", U(e->b));
        break;
    case EV_RTP_STOPPED:
        snprintf(buf, size, "rtp stopped");
        break;
    case EV_IGMP_ERROR:
        snprintf(buf, size, "cannot join %s (lwIP error %ld)", ip_str(e->a).s, (long)(int32_t)e->b);
        break;
    case EV_STREAM_START:
        snprintf(buf, size, "stream start, ssrc %08lx, %lu samples/packet", U(e->a), U(e->b));
        break;
    case EV_STREAM_TIMEOUT:
        snprintf(buf, size, "stream lost (no packet)");
        break;
    case EV_RESYNC:
        snprintf(buf, size, "resync (%s), margin was %ld samples", jb_resync_name((jb_resync_t)e->a),
                 (long)(int32_t)e->b);
        break;
    case EV_AUDIO_DMA_ERR:
        snprintf(buf, size, "audio DMA error, flags %02lx DAC_SR %08lx", U(e->a), U(e->b));
        break;
    case EV_ETH_DMA_ERR:
        snprintf(buf, size, "ethernet DMA fatal error, DMACSR %08lx", U(e->a));
        break;
    case EV_PTP_ON:
        snprintf(buf, size, "ptp started, domain %lu", U(e->a));
        break;
    case EV_PTP_OFF:
        snprintf(buf, size, "ptp stopped");
        break;
    case EV_PTP_MASTER:
        snprintf(buf, size, "ptp master %06lx.%04lx.%06lx", U(e->a >> 8),
                 U(((e->a & 0xFFu) << 8) | (e->b >> 24)), U(e->b & 0xFFFFFFu));
        break;
    case EV_PTP_NO_MASTER:
        snprintf(buf, size, "ptp master lost");
        break;
    case EV_PTP_LOCKED:
        snprintf(buf, size, "ptp locked, crystal corrected by %ld ppm, path delay %lu ns",
                 (long)(int32_t)e->a, U(e->b));
        break;
    case EV_PTP_UNLOCKED:
        snprintf(buf, size, "ptp unlocked");
        break;
    case EV_CLOCK_PTP:
        snprintf(buf, size, "plays on the ptp time");
        break;
    case EV_CLOCK_ADAPTIVE:
        snprintf(buf, size, "plays on the recovered sender clock");
        break;
    }
}

static void cmd_log(EmbeddedCli *cli, char *args, void *ctx)
{
    (void)cli;
    (void)ctx;
    const char *a = arg(args, 1);
    if (strcmp(a, "on") == 0 || strcmp(a, "off") == 0) {
        s_log_live = a[1] == 'n';
        return;
    }
    uint32_t cursor = 0;
    ev_t e;
    char line[120];
    while (ev_next(&cursor, &e)) {
        format_event(&e, line, sizeof(line));
        out("%s\r\n", line);
    }
    out("live events: %s (log on|off)\r\n", s_log_live ? "on" : "off");
}

/* ---------------------------------------------------------------- status */

static void print_net(void)
{
    eth_link_t link;
    net_get_link(&link);
    const struct netif *n = net_if();
    out("link     : ");
    if (link.up) {
        out("%lu Mbit/s %s duplex\r\n", U(link.mbps), link.full_duplex ? "full" : "half");
    } else {
        out("down\r\n");
    }
    out("mac      : %02x:%02x:%02x:%02x:%02x:%02x\r\n", n->hwaddr[0], n->hwaddr[1], n->hwaddr[2],
        n->hwaddr[3], n->hwaddr[4], n->hwaddr[5]);
    out("address  : %s", ip_str(ip4_addr_get_u32(netif_ip4_addr(n))).s);
    out(" mask %s", ip_str(ip4_addr_get_u32(netif_ip4_netmask(n))).s);
    out(" gw %s (%s)\r\n", ip_str(ip4_addr_get_u32(netif_ip4_gw(n))).s,
        net_is_dhcp() ? "dhcp" : "static");
}

static void print_channel(uint32_t ch)
{
    out("--- channel %lu, PA%lu\r\n", U(ch + 1u), U(4u + ch));
}

static void print_rtp(uint32_t ch, const jb_snapshot_t *s)
{
    static const char *const modes[] = { "off", "unicast", "multicast" };
    rtp_session_t r;
    rtp_session_get(ch, &r);
    out("rtp      : %s", modes[r.mode]);
    if (r.mode == RTP_MULTICAST) {
        out(" %s", ip_str(ip4_addr_get_u32(&r.group)).s);
    }
    if (r.mode != RTP_OFF) {
        out(" port %u", r.port);
    }
    out("\r\nstream   : %s", s->active ? (s->tracking ? "playing, clock locked" : "playing, acquiring clock")
                                       : (s->tone ? "test tone" : "idle"));
    if (s->active) {
        out(", from %s:%u ssrc %08lx pt %u, %lu samples/packet", ip_str(ip4_addr_get_u32(&r.src_ip)).s,
            r.src_port, U(s->ssrc), s->payload_type, U(s->packet_len));
    }
    out("\r\n");
}

/* PTP is locked, but the stream cannot use it */
static void print_why_not_ptp(const jb_snapshot_t *s)
{
    if (!s->active || !s->media_seen) {
        return;
    }
    if (s->media_lead < 4 && s->media_lead > -(int32_t)AUDIO_FS_HZ / 10) {
        out("note     : not on the ptp time: packets %s us too late, increase the latency\r\n",
            fix(SAMPLES_TO_US(4 - s->media_lead), 0).s);
    } else if (s->media_lead < 0 || s->media_lead > (int32_t)JB_MAX_AHEAD) {
        out("note     : not on the ptp time: unrelated timestamps, see 'help ptp'\r\n");
    }
}

static void print_codec(uint32_t ch)
{
    codec_t codec = audio_get_codec(ch);
    out("codec    : %s", audio_codec_name(codec));
#if OPUS_ENABLED
    if (codec == CODEC_OPUS) {
        opus_stats_t o;
        opus_rx_get(ch, &o);
        out(", decoded %lu, hidden %lu (%lu with redundancy), too late %lu, errors %lu, overflow %lu",
            U(o.decoded), U(o.hidden), U(o.fec), U(o.too_late), U(o.errors), U(o.overflow));
    }
#endif
    out("\r\n");
}

static void print_audio(uint32_t ch, const jb_snapshot_t *s)
{
    print_codec(ch);
    out("latency  : %s ms configured", fix(SAMPLES_TO_MS(s->latency_cfg), 2).s);
    if (s->active) {
        out(", %s ms now (packet %s + margin %s + dac %s)", fix(SAMPLES_TO_MS(s->latency), 2).s,
            fix(SAMPLES_TO_MS(s->packet_len), 2).s, fix(SAMPLES_TO_MS(s->margin_f), 2).s,
            fix(SAMPLES_TO_MS(JB_PIPELINE), 2).s);
    }
    out("\r\nmargin   : target %s us, minimum %s us", fix(SAMPLES_TO_US(s->target), 0).s,
        fix(SAMPLES_TO_US(s->margin_min), 0).s);
    if (s->active && s->decode_len != 0u) {
        out(" + %s us to decode", fix(SAMPLES_TO_US(s->decode_len), 0).s);
    }
    out("\r\n");
    if (s->active) {
        out("jitter   : %s us\r\n", fix(SAMPLES_TO_US(s->jitter), 1).s);
        if ((float)(s->packet_len + JB_PIPELINE) + s->target > (float)s->latency_cfg) {
            out("note     : this latency cannot be reached with these packets, see 'help audio'\r\n");
        }
    }
    if (s->on_media) {
        out("clock    : ptp, error %s us", fix(SAMPLES_TO_US(s->phase), 1).s);
        out(" (%s ppm)\r\n", fix(s->ppm, 2).s);
    } else {
        out("clock    : %s ppm (sender)\r\n", fix(s->ppm, 2).s);
        print_why_not_ptp(s);
    }
    out("volume   : %lu %%\r\n", U(audio_get_volume(ch)));
}

#if PTP_ENABLED
static void print_ptp(bool details)
{
    ptp_status_t p;
    ptp_get(&p);
    out("ptp      : %s", ptp_state_name(&p));
    if (p.enabled) {
        out(", domain %u", p.domain);
    }
    if (p.has_master) {
        out(", master %s at %s", clock_id_str(p.master).s, ip_str(p.master_ip).s);
    }
    out("\r\n");
    if (!details) {
        return;
    }
    if (p.has_master) {
        out("grandmst : %s\r\n", clock_id_str(p.grandmaster).s);
    }
    if (p.enabled) {
        out("time     : %lu s\r\n", U(p.seconds));
        out("offset   : %s us last", fix(p.offset_ns / 1e3f, 2).s);
        out(", %s us mean absolute\r\n", fix(p.noise_ns / 1e3f, 2).s);
        out("delay    : %s us one way\r\n", fix(p.delay_ns / 1e3f, 2).s);
        out("rate     : %s ppm added to the crystal\r\n", fix(p.ppb / 1e3f, 3).s);
        out("messages : sync %lu, delay %lu, malformed %lu, not dated %lu, spikes ignored %lu, time set %lu\r\n",
            U(p.stats.syncs), U(p.stats.delays), U(p.stats.malformed), U(p.stats.no_timestamp),
            U(p.stats.spikes), U(p.stats.steps));
    }
    for (uint32_t ch = 0; ch < AUDIO_CHANNELS; ch++) {
        jb_snapshot_t s;
        audio_get(ch, &s, false);
        out("channel %lu: %s", U(ch + 1u), s.on_media ? "on the ptp time" : s.active ? "recovered clock" : "idle");
        if (s.on_media) {
            out(", error %s us", fix(SAMPLES_TO_US(s.phase), 1).s);
        }
        out(", media offset %lu\r\n", U(audio_get_media_offset(ch)));
        print_why_not_ptp(&s);
    }
}
#endif

static void cmd_status(EmbeddedCli *cli, char *args, void *ctx)
{
    (void)cli; (void)args; (void)ctx;
    out("uptime   : %lu s, heap free %lu bytes (min %lu)\r\n", U(xTaskGetTickCount() / configTICK_RATE_HZ),
        U(xPortGetFreeHeapSize()), U(xPortGetMinimumEverFreeHeapSize()));
    out("clock    : board error %s ppm, compensated\r\n", fix(clock_cal_ppm(), 1).s);
    print_net();
#if PTP_ENABLED
    print_ptp(false);
#endif
    for (uint32_t ch = 0; ch < AUDIO_CHANNELS; ch++) {
        jb_snapshot_t s;
        audio_get(ch, &s, false);
        print_channel(ch);
        print_rtp(ch, &s);
        print_audio(ch, &s);
    }
}

static void print_stages(uint32_t ch)
{
    jb_snapshot_t s;
    rtp_session_t r;
    char map[MAP_CHARS + 1u];
    audio_get(ch, &s, false);
    rtp_session_get(ch, &r);
    audio_ring_map(ch, map, MAP_CHARS, 4);

    print_channel(ch);
    out("2 udp       datagrams %lu, other destination %lu, not rtp %lu\r\n", U(r.datagrams),
        U(r.filtered), U(r.invalid));
    out("3 rtp       packets %lu, bad size %lu, lost %lu, reordered %lu, late %lu\r\n",
        U(s.stats.packets), U(s.stats.malformed), U(s.stats.lost), U(s.stats.reordered), U(s.stats.late));
    out("4 buffer    samples %lu, margin %s [%s", U(s.stats.samples), fix(s.margin_f, 1).s,
        fix(s.margin_lo, 1).s);
    out("..%s], resyncs %lu (last: %s)\r\n", fix(s.margin_hi, 1).s, U(s.stats.resyncs),
        jb_resync_name(s.resync_last));
    out("            |%s| # audio  ~ concealed  . empty\r\n", map);
    if (audio_get_codec(ch) == CODEC_OPUS) {
        out("  ");
        print_codec(ch);
    }
    out("5 dac       concealed %lu samples in %lu gaps, tick overruns %lu, clock %s ppm\r\n",
        U(s.stats.concealed), U(s.stats.gaps), U(s.stats.underruns), fix(s.ppm, 2).s);
}

/* Counters along the path of a sample, from the wire to the pin */
static void cmd_stats(EmbeddedCli *cli, char *args, void *ctx)
{
    (void)cli; (void)ctx;
    if (strcmp(arg(args, 1), "reset") == 0) {
        audio_reset_stats();
        rtp_session_reset_counters();
#if PTP_ENABLED
        ptp_reset_stats();
#endif
        memset(&g_eth_stats, 0, sizeof(g_eth_stats));
        memset(g_prof, 0, sizeof(g_prof));
        return;
    }
    const eth_stats_t e = g_eth_stats;
    out("1 ethernet  rx %lu, errors %lu, starved %lu, irq %lu | tx %lu, dropped %lu\r\n", U(e.rx_frames),
        U(e.rx_errors), U(e.rx_starved), U(e.irqs), U(e.tx_frames), U(e.tx_dropped));
    for (uint32_t ch = 0; ch < AUDIO_CHANNELS; ch++) {
        print_stages(ch);
    }
}

static void cmd_prof(EmbeddedCli *cli, char *args, void *ctx)
{
    (void)cli; (void)args; (void)ctx;
    static const char *const names[PROF_COUNT] = {
        "eth irq -> task", "lwIP input", "rtp + buffer", "audio tick", "opus decode",
        "opus conceal", "web send",
    };
    const float us = 1e6f / (float)CPU_HZ;
    out("stage             last us    avg us    max us       count\r\n");
    for (unsigned i = 0; i < PROF_COUNT; i++) {
        const prof_stat_t p = g_prof[i];
        out("%-16s", names[i]);
        out("%9s", fix((float)p.last * us, 2).s);
        out(" %9s", fix((float)p.avg_q4 / 16.0f * us, 2).s);
        out(" %9s  %10lu\r\n", fix((float)p.max * us, 2).s, U(p.count));
    }
}

static void cmd_tasks(EmbeddedCli *cli, char *args, void *ctx)
{
    (void)cli; (void)args; (void)ctx;
    static TaskStatus_t now[MAX_TASKS];
    static uint32_t prev_run[MAX_TASKS + 1u]; /* by task number */
    static uint32_t prev_total;
    static const char states[] = "XRBSD?"; /* running ready blocked suspended deleted */

    configRUN_TIME_COUNTER_TYPE total;
    UBaseType_t n = uxTaskGetSystemState(now, MAX_TASKS, &total);
    uint32_t period = (uint32_t)total - prev_total;
    prev_total = (uint32_t)total;

    out("task         prio state  cpu %%  free stack (words)\r\n");
    for (UBaseType_t i = 0; i < n; i++) {
        const TaskStatus_t *t = &now[i];
        uint32_t run = (uint32_t)t->ulRunTimeCounter;
        uint32_t used = run;
        if (t->xTaskNumber <= MAX_TASKS) {
            used = run - prev_run[t->xTaskNumber];
            prev_run[t->xTaskNumber] = run;
        }
        out("%-12s %4lu   %c   %6s  %lu\r\n", t->pcTaskName, U(t->uxCurrentPriority),
            states[t->eCurrentState < 5 ? t->eCurrentState : 5],
            fix(period ? 100.0f * (float)used / (float)period : 0.0f, 2).s, U(t->usStackHighWaterMark));
    }
    out("cpu load since the previous 'tasks' command, interrupts included in the task they preempt\r\n");
}

/* ----------------------------------------------------------------- watch */

static void watch_channel(uint32_t ch, const jb_snapshot_t *s)
{
    static uint32_t  last_us[AUDIO_CHANNELS];
    static jb_stats_t last[AUDIO_CHANNELS];
    char map[MAP_CHARS + 1u];
    char line[200];

    audio_ring_map(ch, map, MAP_CHARS, 4);
    uint32_t now = micros();
    float    us  = (float)(now - last_us[ch]) * (1.0f - clock_cal_ppm() * 1e-6f);
    uint32_t pps = (uint32_t)((float)(s->stats.packets - last[ch].packets) * 1e6f / us + 0.5f);
    const jb_stats_t l = s_watch_first ? s->stats : last[ch];
    last[ch]    = s->stats;
    last_us[ch] = now;

    snprintf(line, sizeof(line), "%2lu %6lu %7s %7s (%5s..%5s) %9s %8s%c %5lu %5lu %5lu %5lu  |%s|",
             U(ch + 1u), U(pps), fix(s->active ? SAMPLES_TO_MS(s->latency) : 0.0f, 3).s,
             fix(SAMPLES_TO_US(s->margin_f), 0).s, fix(SAMPLES_TO_US(s->margin_lo), 0).s,
             fix(SAMPLES_TO_US(s->margin_hi), 0).s, fix(SAMPLES_TO_US(s->jitter), 1).s,
             fix(s->ppm, 2).s, s->tracking ? '*' : ' ', U(s->stats.lost - l.lost),
             U(s->stats.late - l.late), U(s->stats.concealed - l.concealed),
             U(s->stats.resyncs - l.resyncs), map);
    embeddedCliPrint(s_cli, line);
}

static void watch_print(void)
{
    if (s_watch_lines++ % 20u == 0u) {
        embeddedCliPrint(s_cli, "ch  pkt/s  lat ms  margin us (min..max)    jit us      ppm   lost  late  conc rsync  buffer");
    }
    for (uint32_t ch = 0; ch < AUDIO_CHANNELS; ch++) {
        jb_snapshot_t s;
        rtp_session_t r;
        audio_get(ch, &s, true);
        rtp_session_get(ch, &r);
        if (r.mode != RTP_OFF) {
            watch_channel(ch, &s);
        }
    }
    s_watch_first = false;
}

static void cmd_watch(EmbeddedCli *cli, char *args, void *ctx)
{
    (void)cli; (void)ctx;
    const char *a = arg(args, 1);
    uint32_t ms = 1000;
    if (strcmp(a, "off") == 0) {
        ms = 0;
    } else if (*a != '\0' && (!parse_u32(a, 60000u, &ms) || ms < 100u)) {
        out("usage: watch [period in ms, 100..60000 | off]\r\n");
        return;
    }
    s_watch_ms = ms;
    s_watch_lines = 0;
    s_watch_first = true;
    if (ms != 0u) {
        out("Ctrl-C or 'watch off' to stop\r\n");
    }
}

/* ----------------------------------------------------------------- scope */

#define SCOPE_SAMPLES 4096u /* 85 ms */
#define SCOPE_AUTO    (-1)

static const uint16_t s_tdiv_us[] = { 50, 100, 200, 500, 1000, 2000, 5000 };
#define TDIV_COUNT ((int)(sizeof(s_tdiv_us) / sizeof(s_tdiv_us[0])))

static float tdiv_span(int tdiv) /* samples in the window */
{
    return (float)(s_tdiv_us[tdiv] * SCOPE_DIVS) * ((float)AUDIO_FS_HZ / 1e6f);
}

/* Returns the time base in use */
static int scope_frame(uint32_t ch, int tdiv, bool ascii)
{
    static int16_t samples[SCOPE_SAMPLES];
    static uint8_t concealed[SCOPE_SAMPLES];
    static char    row[SCOPE_ROW_SIZE];
    static const uint8_t scales[] = { 1, 2, 5, 10, 20, 50, 100 }; /* % of full scale */

    if (!audio_capture(ch, samples, concealed, SCOPE_SAMPLES)) {
        out("capture overrun\x1b[K\r\n");
        return tdiv;
    }
    scope_info_t s;
    scope_analyse(samples, SCOPE_SAMPLES, &s);

    if (tdiv == SCOPE_AUTO) { /* at least two periods, 1 ms/div without a frequency */
        tdiv = 4;
        if (s.period > 0.0f) {
            for (tdiv = 0; tdiv < TDIV_COUNT - 1 && tdiv_span(tdiv) < 2.0f * s.period; tdiv++) { }
        }
    }
    float start = s.triggered ? s.trigger : 0.0f;
    if (start + tdiv_span(tdiv) > (float)SCOPE_SAMPLES) {
        start = 0.0f;
    }
    int32_t  peak  = s.max > -s.min ? s.max : -s.min;
    uint32_t scale = 0;
    while (scale < sizeof(scales) - 1u && (float)peak > (float)scales[scale] * 327.68f) {
        scale++;
    }
    scope_draw(samples, concealed, SCOPE_SAMPLES, start, tdiv_span(tdiv), (float)scales[scale] * 327.68f);

    out("channel %lu: ", U(ch + 1u));
    if (s.period > 0.0f) {
        out("%s Hz", fix((float)AUDIO_FS_HZ / s.period, 1).s);
    } else {
        out(s.triggered ? "not periodic" : "no signal");
    }
    out(", peak %s %%, ", fix((float)peak / 327.68f, 1).s);
    out("rms %s %% of full scale, after volume (%lu %%)\x1b[K\r\n", fix(s.rms / 327.68f, 1).s,
        U(audio_get_volume(ch)));
    for (uint32_t r = 0; r < SCOPE_ROWS; r++) {
        if (r == 0u || r == SCOPE_ROWS - 1u) {
            out("%c%3u %% ", r == 0u ? '+' : '-', scales[scale]);
        } else {
            out(r == SCOPE_ROWS / 2u ? "   0 %% " : "       ");
        }
        console_write(row, scope_row(row, r, ascii));
        out("\x1b[K\r\n");
    }
    size_t marks = scope_marks(row);
    if (marks != 0u) {
        out("conceal");
        console_write(row, marks);
    }
    out("\x1b[K\r\n%s ms/div", fix((float)s_tdiv_us[tdiv] / 1000.0f, 2).s);
    return tdiv;
}

/* Runs until a key is pressed; live events are displayed afterwards. */
static void cmd_scope(EmbeddedCli *cli, char *args, void *ctx)
{
    (void)cli; (void)ctx;
    bool ascii = false, once = false, hold = false;
    uint16_t i;
    int given = take_channel(args, &i);
    uint32_t ch = given < 0 ? 0u : (uint32_t)given;
    for (; i <= embeddedCliGetTokenCount(args); i++) {
        if (strcmp(arg(args, i), "ascii") == 0) {
            ascii = true;
        } else if (strcmp(arg(args, i), "once") == 0) {
            once = true;
        } else {
            out("usage: scope [1|2] [once] [ascii]\r\n");
            return;
        }
    }
    if (once) {
        scope_frame(ch, SCOPE_AUTO, ascii);
        out("\r\n");
        return;
    }

    int wanted = SCOPE_AUTO, used = 0;
    out("\x1b[2J");
    for (;;) {
        if (!hold) {
            out("\x1b[H");
            used = scope_frame(ch, wanted, ascii);
            out("%s | 1/2 channel, +/- zoom, a auto, space hold, q quit\x1b[J", wanted == SCOPE_AUTO ? " (auto)" : "");
        }
        ulTaskNotifyTakeIndexed(0, pdTRUE, pdMS_TO_TICKS(100));
        char c;
        while (console_read(&c, 1) != 0u) {
            if (c == 'q' || c == KEY_CTRL_C) {
                out("\r\n");
                return;
            } else if (c == ' ') {
                hold = !hold;
            } else if (c >= '1' && c < (char)('1' + AUDIO_CHANNELS)) {
                ch = (uint32_t)(c - '1');
            } else if (c == 'a') {
                wanted = SCOPE_AUTO;
            } else if (c == '+' && used > 0) {
                wanted = --used;
            } else if (c == '-' && used < TDIV_COUNT - 1) {
                wanted = ++used;
            }
        }
    }
}

/* --------------------------------------------------------- configuration */

static void cmd_net(EmbeddedCli *cli, char *args, void *ctx)
{
    (void)cli; (void)ctx;
    const char *a = arg(args, 1);
    if (*a == '\0') {
        print_net();
        return;
    }
    if (strcmp(a, "dhcp") == 0) {
        net_use_dhcp();
        return;
    }
    if (strcmp(a, "static") == 0) {
        ip4_addr_t ip, mask, gw;
        IP4_ADDR(&mask, 255, 255, 255, 0);
        ip4_addr_set_any(&gw);
        bool ok = ip4addr_aton(arg(args, 2), &ip) != 0 && !ip4_addr_ismulticast(&ip) &&
                  !ip4_addr_isany_val(ip);
        if (ok && *arg(args, 3) != '\0') {
            ok = ip4addr_aton(arg(args, 3), &mask) != 0 && ip4_addr_netmask_valid(ip4_addr_get_u32(&mask));
        }
        if (ok && *arg(args, 4) != '\0') {
            ok = ip4addr_aton(arg(args, 4), &gw) != 0;
        }
        if (ok) {
            net_use_static(&ip, &mask, &gw);
            return;
        }
    }
    out("usage: net [dhcp | static <ip> [mask] [gateway]]\r\n");
}

/* One channel, or all of them when the command gives none (-1) */
static void print_channels(int given, void (*print)(uint32_t ch, const jb_snapshot_t *s))
{
    for (uint32_t ch = 0; ch < AUDIO_CHANNELS; ch++) {
        if (given < 0 || given == (int)ch) {
            jb_snapshot_t s;
            audio_get(ch, &s, false);
            print_channel(ch);
            print(ch, &s);
        }
    }
}

static void cmd_rtp(EmbeddedCli *cli, char *args, void *ctx)
{
    (void)cli; (void)ctx;
    uint16_t at, port;
    int given = take_channel(args, &at);
    uint32_t ch = given < 0 ? 0u : (uint32_t)given;
    const char *a = arg(args, at);
    bool ok = true;
    if (*a == '\0') {
        print_channels(given, print_rtp);
        return;
    }
    if (strcmp(a, "off") == 0) {
        rtp_session_stop(ch);
    } else if (strcmp(a, "unicast") == 0 && parse_port(ch, arg(args, at + 1u), &port)) {
        ok = rtp_session_unicast(ch, port);
    } else if (strcmp(a, "multicast") == 0 && parse_port(ch, arg(args, at + 2u), &port)) {
        ip4_addr_t group;
        if (!ip4addr_aton(arg(args, at + 1u), &group) || !ip4_addr_ismulticast(&group)) {
            out("the group must be in 224.0.0.0 .. 239.255.255.255\r\n");
            return;
        }
        ok = rtp_session_multicast(ch, &group, port);
    } else {
        out("usage: rtp [1|2] [off | unicast [port] | multicast <group> [port]]\r\n");
    }
    if (!ok) {
        out("failed, see 'log'\r\n");
    }
}

static void cmd_audio(EmbeddedCli *cli, char *args, void *ctx)
{
    (void)cli; (void)ctx;
    uint16_t at;
    int given = take_channel(args, &at);
    uint32_t ch = given < 0 ? 0u : (uint32_t)given;
    const char *a = arg(args, at);
    const char *value = arg(args, at + 1u);
    uint32_t v, m;
    codec_t codec;

    if (*a == '\0') {
        print_channels(given, print_audio);
    } else if (strcmp(a, "latency") == 0 && parse_u32(value, AUDIO_LATENCY_MAX_US, &v) && v >= 250u) {
        jb_snapshot_t s;
        audio_get(ch, &s, false);
        m = SAMPLES_TO_US(s.margin_min);
        if (*arg(args, at + 2u) != '\0' && !parse_u32(arg(args, at + 2u), AUDIO_MARGIN_MAX_US, &m)) {
            out("invalid margin\r\n");
            return;
        }
        audio_set_latency(ch, US_TO_SAMPLES(v), US_TO_SAMPLES(m));
    } else if (strcmp(a, "codec") == 0 && audio_codec_parse(value, &codec)) {
        if (!audio_set_codec(ch, codec)) {
            out("not in this build (OPUS=0)\r\n");
        }
    } else if (strcmp(a, "volume") == 0 && parse_u32(value, 100u, &v)) {
        audio_set_volume(ch, v);
    } else if (strcmp(a, "tone") == 0 && strcmp(value, "off") == 0) {
        audio_set_tone(ch, 0);
    } else if (strcmp(a, "tone") == 0 && parse_u32(value, AUDIO_FS_HZ / 2u, &v)) {
        audio_set_tone(ch, v);
    } else {
        out("usage: audio [1|2] [codec l16|opus | latency <us> [min margin us] | volume <0-100> | tone <Hz>|off]\r\n");
    }
}

#if PTP_ENABLED
static void cmd_ptp(EmbeddedCli *cli, char *args, void *ctx)
{
    (void)cli; (void)ctx;
    uint16_t at;
    int given = take_channel(args, &at); /* ptp 2 offset <n> */
    const char *a = arg(args, at);
    const char *value = arg(args, at + 1u);
    uint32_t v;

    if (*a == '\0' && given < 0) {
        print_ptp(true);
    } else if (strcmp(a, "on") == 0 || strcmp(a, "off") == 0) {
        if (!ptp_enable(a[1] == 'n')) {
            out("failed: refused by the network stack\r\n");
        }
    } else if (strcmp(a, "domain") == 0 && parse_u32(value, 127u, &v)) {
        ptp_set_domain((uint8_t)v);
    } else if (strcmp(a, "offset") == 0 && parse_u32(value, 0xFFFFFFFFu, &v)) {
        audio_set_media_offset(given < 0 ? 0u : (uint32_t)given, v);
    } else {
        out("usage: ptp [on | off | domain <0-127> | [1|2] offset <timestamp>]\r\n");
    }
}
#endif

static void cmd_reboot(EmbeddedCli *cli, char *args, void *ctx)
{
    (void)cli; (void)args; (void)ctx;
    out("rebooting\r\n");
    vTaskDelay(pdMS_TO_TICKS(50));
    NVIC_SystemReset();
}

static const CliCommandBinding s_commands[] = {
    { "status", "Overview: network, stream, latency, clock", true, NULL, cmd_status },
    { "stats", "Counters of each stage, from ethernet to DAC\r\n\tstats reset: clear them", true, NULL, cmd_stats },
    { "watch", "Live stream view\r\n\twatch [period ms] | off (or Ctrl-C)", true, NULL, cmd_watch },
    { "scope", "Oscilloscope view of the signal sent to the DAC\r\n"
               "\tscope [1|2] [ascii]: live, q or Ctrl-C to quit\r\n\tscope [1|2] once [ascii]: one picture", true, NULL, cmd_scope },
    { "log", "Event history\r\n\tlog on|off: live display", true, NULL, cmd_log },
    { "prof", "Execution time of each stage", true, NULL, cmd_prof },
    { "tasks", "FreeRTOS tasks, CPU load and stacks", true, NULL, cmd_tasks },
    { "net", "Address configuration\r\n\tnet dhcp\r\n\tnet static <ip> [mask] [gateway]", true, NULL, cmd_net },
    { "rtp", "Stream selection\r\n"
             "\trtp [1|2] unicast [port]\r\n\trtp [1|2] multicast <group> [port]\r\n\trtp [1|2] off\r\n"
             "\tSettings apply to channel 1 when no channel is given", true, NULL, cmd_rtp },
    { "audio", "Audio settings\r\n"
               "\taudio [1|2] codec l16|opus: what the sender uses. Opus frames of 2.5 to 60 ms\r\n"
               "\taudio [1|2] latency <us> [min margin us]: packet + margin + DAC. The margin never goes\r\n"
               "\t  below its minimum, so 1 ms needs packets of 500 us or less.\r\n"
               "\t  Opus adds the time to decode: 2.5 ms frames play with 4.7 ms\r\n"
               "\taudio [1|2] volume <0-100>\r\n\taudio [1|2] tone <Hz>|off: test signal\r\n"
               "\tSettings apply to channel 1 when no channel is given", true, NULL, cmd_audio },
#if PTP_ENABLED
    { "ptp", "PTP slave (IEEE 1588-2008), for senders on the same PTP time\r\n"
             "\tptp: state and measurements\r\n\tptp on|off\r\n\tptp domain <0-127>\r\n"
             "\tptp [1|2] offset <timestamp>: 'mediaclk:direct=' value of the stream, 0 by default\r\n"
             "\tOnce locked, a sample is played at its timestamp + latency. A stream whose\r\n"
             "\ttimestamps do not follow the PTP time keeps its recovered clock", true, NULL, cmd_ptp },
#endif
    { "reboot", "Restart the board", true, NULL, cmd_reboot },
};

/* ------------------------------------------------------------------ task */

static void cli_write_char(EmbeddedCli *cli, char c)
{
    (void)cli;
    console_write(&c, 1);
}

static void cli_unknown(EmbeddedCli *cli, CliCommand *cmd)
{
    (void)cli;
    out("unknown command '%s', try 'help'\r\n", cmd->name);
}

static void shell_task(void *param)
{
    (void)param;
    TickType_t last_watch = 0;

    console_set_reader(xTaskGetCurrentTaskHandle());
    out("\r\n\r\nRTP receiver, NUCLEO-H753ZI - type 'help'\r\n");
    embeddedCliProcess(s_cli);

    for (;;) {
        /* 50 ms polling period for the live events */
        ulTaskNotifyTakeIndexed(0, pdTRUE, pdMS_TO_TICKS(50));

        char c;
        while (console_read(&c, 1) != 0u) {
            if (c == KEY_CTRL_C) {
                s_watch_ms = 0;
                continue;
            }
            embeddedCliReceiveChar(s_cli, c);
            embeddedCliProcess(s_cli);
        }

        ev_t e;
        while (ev_next(&s_log_cursor, &e)) {
            if (s_log_live) {
                char line[120];
                format_event(&e, line, sizeof(line));
                embeddedCliPrint(s_cli, line);
            }
        }

        TickType_t now = xTaskGetTickCount();
        if (s_watch_ms != 0u && now - last_watch >= pdMS_TO_TICKS(s_watch_ms)) {
            last_watch = now;
            watch_print();
        }
    }
}

void shell_init(void)
{
    const uint16_t count = sizeof(s_commands) / sizeof(s_commands[0]);
    EmbeddedCliConfig *cfg = embeddedCliDefaultConfig();
    cfg->invitation        = "rtp> ";
    cfg->rxBufferSize      = 64;
    cfg->cmdBufferSize     = 96;
    cfg->historyBufferSize = 256;
    cfg->maxBindingCount   = count;
    cfg->cliBuffer         = s_cli_buffer;
    cfg->cliBufferSize     = sizeof(s_cli_buffer);
    s_cli = embeddedCliNew(cfg);
    configASSERT(s_cli != NULL);
    s_cli->writeChar = cli_write_char;
    s_cli->onCommand = cli_unknown;
    for (uint16_t i = 0; i < count; i++) {
        configASSERT(embeddedCliAddBinding(s_cli, s_commands[i]));
    }
    configASSERT(xTaskCreate(shell_task, "shell", 768, NULL, TASK_PRIO_SHELL, NULL));
}
