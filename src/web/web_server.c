#include "web_server.h"

#include <stdio.h>
#include <string.h>

#include "FreeRTOS.h"
#include "task.h"

#include "lwip/tcp.h"
#include "lwip/tcpip.h"

#include "app_config.h"
#include "board.h"
#include "prof.h"
#include "web_api.h"

#define CONNECTIONS  6u /* what a browser opens at most */
#define RX_SIZE      2048u
#define HEAD_SIZE    320u
#define IDLE_TIMEOUT pdMS_TO_TICKS(15000)
#define POLL_PERIOD  2u /* in units of 500 ms */

/*
 * One connection. Everything is protected by the lwIP core lock, except while
 * 'in_task' is set: the web task then owns head, body and the first 'taken' bytes
 * of rx, and the slot cannot be used again.
 */
typedef struct {
    struct tcp_pcb *pcb;    /* NULL: closed */
    TickType_t      active; /* last activity */
    bool            in_task;
    bool            closing; /* close once the response is sent */
    size_t          rx_len;
    size_t          seen; /* bytes already parsed, request incomplete */

    /* Response, sent without copy: the buffers are kept until acknowledged */
    const uint8_t *part[2];
    size_t         part_len[2];
    size_t         total; /* 0: no response */
    size_t         queued;
    size_t         acked;

    uint8_t body[WEB_BODY_SIZE] __attribute__((aligned(4)));
    char    head[HEAD_SIZE];
    char    rx[RX_SIZE];
} conn_t;

static conn_t       s_conn[CONNECTIONS] AXI_SECTION;
static TaskHandle_t s_task;

/* ------------------------------------------------- lwIP side, lock held */

/* Returns ERR_ABRT if the pcb was aborted, as lwIP callbacks must */
static err_t conn_close(conn_t *c, bool abort)
{
    struct tcp_pcb *pcb = c->pcb;
    c->pcb   = NULL;
    c->total = 0;
    tcp_arg(pcb, NULL);
    tcp_recv(pcb, NULL);
    tcp_sent(pcb, NULL);
    tcp_err(pcb, NULL);
    tcp_poll(pcb, NULL, 0);
    if (abort || tcp_close(pcb) != ERR_OK) {
        tcp_abort(pcb);
        return ERR_ABRT;
    }
    return ERR_OK;
}

/* Queue what fits in the send buffer: TCP_SND_BUF bytes at most */
static void conn_send(conn_t *c)
{
    uint32_t t0 = cycles();
    while (c->queued < c->total) {
        bool   first  = c->queued < c->part_len[0];
        size_t offset = first ? c->queued : c->queued - c->part_len[0];
        size_t len    = c->part_len[first ? 0 : 1] - offset;
        size_t room   = tcp_sndbuf(c->pcb);
        len = len < room ? len : room;
        if (len == 0u) {
            break;
        }
        bool more = c->queued + len < c->total;
        if (tcp_write(c->pcb, c->part[first ? 0 : 1] + offset, (u16_t)len,
                      more ? TCP_WRITE_FLAG_MORE : 0) != ERR_OK) {
            break; /* out of memory: on_sent or on_poll tries again */
        }
        c->queued += len;
    }
    tcp_output(c->pcb);
    prof_add(PROF_WEB_SEND, cycles() - t0);
}

static err_t on_sent(void *arg, struct tcp_pcb *pcb, u16_t len)
{
    (void)pcb;
    conn_t *c = arg;
    c->active = xTaskGetTickCount();
    c->acked += len;
    if (c->acked < c->total) {
        conn_send(c);
        return ERR_OK;
    }
    c->total = 0;
    if (c->closing) {
        return conn_close(c, false);
    }
    if (c->rx_len != 0u) {
        xTaskNotifyGive(s_task); /* next request already there */
    }
    return ERR_OK;
}

static err_t on_recv(void *arg, struct tcp_pcb *pcb, struct pbuf *p, err_t err)
{
    (void)err;
    conn_t *c = arg;
    if (p == NULL) { /* closed by the peer, which may still wait for the response */
        c->closing = true;
        return c->in_task || c->total != 0u ? ERR_OK : conn_close(c, false);
    }
    /* Copied at once: p holds a buffer of the Ethernet DMA */
    u16_t len = p->tot_len;
    bool  fits = len <= RX_SIZE - c->rx_len;
    if (fits) {
        pbuf_copy_partial(p, c->rx + c->rx_len, len, 0);
        c->rx_len += len;
        c->active = xTaskGetTickCount();
        tcp_recved(pcb, len);
    }
    pbuf_free(p);
    if (!fits) {
        return conn_close(c, true);
    }
    xTaskNotifyGive(s_task);
    return ERR_OK;
}

static err_t on_poll(void *arg, struct tcp_pcb *pcb)
{
    (void)pcb;
    conn_t *c = arg;
    if (!c->in_task && xTaskGetTickCount() - c->active > IDLE_TIMEOUT) {
        return conn_close(c, c->total != 0u);
    }
    if (c->total != 0u) {
        conn_send(c);
    }
    return ERR_OK;
}

static void on_error(void *arg, err_t err)
{
    (void)err;
    conn_t *c = arg;
    c->pcb   = NULL; /* already freed by lwIP */
    c->total = 0;
}

static err_t on_accept(void *arg, struct tcp_pcb *pcb, err_t err)
{
    (void)arg;
    if (err != ERR_OK || pcb == NULL) {
        return ERR_VAL;
    }
    TickType_t now  = xTaskGetTickCount();
    conn_t    *slot = NULL;
    conn_t    *idle = NULL;
    for (uint32_t i = 0; i < CONNECTIONS; i++) {
        conn_t *c = &s_conn[i];
        if (c->in_task) {
            continue;
        }
        if (c->pcb == NULL) {
            slot = c;
        } else if (c->total == 0u && c->rx_len == 0u &&
                   (idle == NULL || now - c->active > now - idle->active)) {
            idle = c;
        }
    }
    if (slot == NULL && idle != NULL) {
        /*
         * Kept alive, but unused for the longest time. Aborted: a normal close would
         * keep its pcb until the peer closes too, and new clients could use them all.
         */
        (void)conn_close(idle, true);
        slot = idle;
    }
    if (slot == NULL) {
        tcp_abort(pcb);
        return ERR_ABRT;
    }
    slot->pcb     = pcb;
    slot->active  = now;
    slot->closing = false;
    slot->rx_len  = 0;
    slot->seen    = 0;
    slot->total   = 0;
    tcp_arg(pcb, slot);
    tcp_recv(pcb, on_recv);
    tcp_sent(pcb, on_sent);
    tcp_err(pcb, on_error);
    tcp_poll(pcb, on_poll, POLL_PERIOD);
    tcp_nagle_disable(pcb);
    return ERR_OK;
}

/* ------------------------------------------------------------- web task */

static const char *reason(int status)
{
    switch (status) {
    case 200: return "OK";
    case 400: return "Bad Request";
    case 403: return "Forbidden";
    case 404: return "Not Found";
    case 405: return "Method Not Allowed";
    case 413: return "Content Too Large";
    case 431: return "Request Header Fields Too Large";
    case 501: return "Not Implemented";
    case 503: return "Service Unavailable";
    default:  return "Internal Server Error";
    }
}

/* Returns false if there was nothing to do */
static bool serve(conn_t *c)
{
    LOCK_TCPIP_CORE();
    size_t len   = c->rx_len;
    bool   ready = c->pcb != NULL && c->total == 0u && len > c->seen;
    c->in_task = ready;
    UNLOCK_TCPIP_CORE();
    if (!ready) {
        return false;
    }

    http_request_t req;
    web_response_t rsp;
    int  size = http_parse(c->rx, len, RX_SIZE, &req);
    int  head = 0;
    bool keep = size > 0 && req.keep_alive;
    if (size > 0) {
        web_api_handle(&req, c->body, &rsp);
    } else if (size < 0) {
        web_api_error(-size, "invalid request", c->body, &rsp);
    }
    if (size != 0) {
        head = snprintf(c->head, HEAD_SIZE,
                        "HTTP/1.1 %d %s\r\nContent-Type: %s\r\nContent-Length: %u\r\n%s"
                        "Cache-Control: no-store\r\nX-Content-Type-Options: nosniff\r\n"
                        "X-Frame-Options: DENY\r\nConnection: %s\r\n\r\n",
                        rsp.status, reason(rsp.status), rsp.type, (unsigned)rsp.len,
                        rsp.gzip ? "Content-Encoding: gzip\r\n" : "", keep ? "keep-alive" : "close");
        configASSERT(head > 0 && head < (int)HEAD_SIZE);
    }

    LOCK_TCPIP_CORE();
    c->in_task = false;
    if (c->pcb == NULL) {
        /* closed in the meantime, the slot is free */
    } else if (size == 0) {
        c->seen = len;
        if (c->closing) { /* the rest will never come */
            (void)conn_close(c, false);
        }
    } else {
        size_t used = size > 0 ? (size_t)size : c->rx_len;
        c->rx_len -= used;
        memmove(c->rx, c->rx + used, c->rx_len);
        c->seen        = 0;
        c->closing     = c->closing || !keep;
        c->part[0]     = (const uint8_t *)c->head;
        c->part_len[0] = (size_t)head;
        c->part[1]     = rsp.body;
        c->part_len[1] = rsp.len;
        c->total       = (size_t)head + rsp.len;
        c->queued      = 0;
        c->acked       = 0;
        c->active      = xTaskGetTickCount();
        conn_send(c);
    }
    UNLOCK_TCPIP_CORE();
    return true;
}

static void web_task(void *arg)
{
    (void)arg;
    LOCK_TCPIP_CORE();
    struct tcp_pcb *pcb = tcp_new();
    if (pcb != NULL && tcp_bind(pcb, IP4_ADDR_ANY, WEB_PORT) == ERR_OK) {
        pcb = tcp_listen(pcb);
        configASSERT(pcb != NULL);
        tcp_accept(pcb, on_accept);
    }
    UNLOCK_TCPIP_CORE();

    for (;;) {
        ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
        bool again;
        do {
            again = false;
            for (uint32_t i = 0; i < CONNECTIONS; i++) {
                again = serve(&s_conn[i]) || again;
            }
        } while (again);
    }
}

void web_init(void)
{
    memset(s_conn, 0, sizeof(s_conn));
    configASSERT(xTaskCreate(web_task, "web", 768, NULL, TASK_PRIO_WEB, &s_task));
}
