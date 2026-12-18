/*
 * Minimal HTTP/1.1 request parser. Portable code, also built by the host tests.
 */
#ifndef HTTP_PARSE_H
#define HTTP_PARSE_H

#include <stdbool.h>
#include <stddef.h>

typedef enum { HTTP_GET, HTTP_POST, HTTP_OTHER } http_method_t;

typedef struct {
    http_method_t method;
    const char   *path;       /* zero terminated, without the query */
    const char   *query;      /* zero terminated, "" when absent */
    const char   *body;       /* not terminated */
    size_t        body_len;
    bool          keep_alive;
    bool          trusted;    /* X-RTP-DAC header present, see web_api.c */
} http_request_t;

/*
 * Returns the size of the first request in buf, 0 if it is not complete yet, or a
 * negative HTTP status if it is refused. buf is only modified when the result is
 * positive. 'capacity' is the largest request the caller can store.
 */
int http_parse(char *buf, size_t len, size_t capacity, http_request_t *req);

/*
 * Value of a parameter in "a=1&b=2", decoded and zero terminated. Returns false if
 * it is missing, malformed or too long.
 */
bool http_param(const char *s, size_t len, const char *name, char *out, size_t size);

#endif
