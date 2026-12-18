/*
 * Content of the web interface: page, state, oscilloscope samples, settings.
 */
#ifndef WEB_API_H
#define WEB_API_H

#include <stddef.h>
#include <stdint.h>

#include "http_parse.h"

#define WEB_SCOPE_SAMPLES 4096u                    /* 85 ms */
#define WEB_BODY_SIZE     (3u * WEB_SCOPE_SAMPLES) /* 16-bit samples and flags */

typedef struct {
    int         status;
    const char *type;
    const void *body; /* 'buf' or constant data */
    size_t      len;
    bool        gzip;
} web_response_t;

/* Web task, without any lock. buf: WEB_BODY_SIZE bytes, aligned on 4. */
void web_api_handle(const http_request_t *req, uint8_t *buf, web_response_t *rsp);

/* JSON error message */
void web_api_error(int status, const char *text, uint8_t *buf, web_response_t *rsp);

/* src/web/index.html, compressed */
extern const uint8_t web_page[], web_page_end[];

#endif
