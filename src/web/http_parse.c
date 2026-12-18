#include "http_parse.h"

#include <string.h>

static char lower(char c)
{
    return c >= 'A' && c <= 'Z' ? (char)(c + 32) : c;
}

/* s[0..len[ equals the lower case text 'ref', whatever its case */
static bool same(const char *s, size_t len, const char *ref)
{
    if (strlen(ref) != len) {
        return false;
    }
    for (size_t i = 0; i < len; i++) {
        if (lower(s[i]) != ref[i]) {
            return false;
        }
    }
    return true;
}

static const char *find(const char *s, const char *end, const char *what)
{
    size_t n = strlen(what);
    for (; (size_t)(end - s) >= n; s++) {
        if (memcmp(s, what, n) == 0) {
            return s;
        }
    }
    return NULL;
}

/* Returns 0 or a negative HTTP status */
static int parse_header(const char *s, const char *end, http_request_t *req)
{
    const char *colon = memchr(s, ':', (size_t)(end - s));
    if (colon == NULL) {
        return -400;
    }
    size_t      name  = (size_t)(colon - s);
    const char *value = colon + 1;
    while (value < end && (*value == ' ' || *value == '\t')) {
        value++;
    }
    while (end > value && (end[-1] == ' ' || end[-1] == '\t')) {
        end--;
    }
    size_t len = (size_t)(end - value);

    if (same(s, name, "content-length")) {
        size_t n = 0;
        if (len == 0u || len > 6u) {
            return len == 0u ? -400 : -413;
        }
        for (size_t i = 0; i < len; i++) {
            if (value[i] < '0' || value[i] > '9') {
                return -400;
            }
            n = n * 10u + (size_t)(value[i] - '0');
        }
        req->body_len = n;
    } else if (same(s, name, "transfer-encoding")) {
        return -501;
    } else if (same(s, name, "connection")) {
        if (same(value, len, "close")) {
            req->keep_alive = false;
        }
    } else if (same(s, name, "x-rtp-dac")) {
        req->trusted = true;
    }
    return 0;
}

int http_parse(char *buf, size_t len, size_t capacity, http_request_t *req)
{
    const char *end  = buf + len;
    const char *stop = find(buf, end, "\r\n\r\n");
    if (stop == NULL) {
        return len >= capacity ? -431 : 0;
    }
    memset(req, 0, sizeof(*req));

    /* Request line: METHOD SP target SP HTTP/1.x */
    const char *eol    = find(buf, end, "\r\n");
    const char *sp1    = memchr(buf, ' ', (size_t)(eol - buf));
    const char *target = sp1 != NULL ? sp1 + 1 : eol;
    const char *sp2    = memchr(target, ' ', (size_t)(eol - target));
    if (sp2 == NULL || *target != '/' || eol - sp2 != 9 || memcmp(sp2 + 1, "HTTP/1.", 7) != 0) {
        return -400;
    }
    size_t method   = (size_t)(sp1 - buf);
    req->method     = method == 3u && memcmp(buf, "GET", 3) == 0    ? HTTP_GET
                      : method == 4u && memcmp(buf, "POST", 4) == 0 ? HTTP_POST
                                                                    : HTTP_OTHER;
    req->keep_alive = sp2[8] != '0';

    for (const char *line = eol + 2; line < stop + 2;) {
        const char *next = find(line, stop + 2, "\r\n");
        int err = parse_header(line, next, req);
        if (err != 0) {
            return err;
        }
        line = next + 2;
    }

    size_t head = (size_t)(stop + 4 - buf);
    if (head + req->body_len > capacity) {
        return -413;
    }
    if (head + req->body_len > len) {
        return 0;
    }

    req->body = stop + 4;
    buf[sp2 - buf] = '\0';
    req->path  = target;
    req->query = "";
    char *q = strchr(buf + (target - buf), '?');
    if (q != NULL) {
        *q = '\0';
        req->query = q + 1;
    }
    return (int)(head + req->body_len);
}

static int hex(char c)
{
    c = lower(c);
    return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : -1;
}

bool http_param(const char *s, size_t len, const char *name, char *out, size_t size)
{
    const char *end = s + len;
    size_t      n   = strlen(name);

    while (s < end) {
        const char *amp = memchr(s, '&', (size_t)(end - s));
        const char *stop = amp != NULL ? amp : end;
        if ((size_t)(stop - s) > n && s[n] == '=' && memcmp(s, name, n) == 0) {
            size_t w = 0;
            for (s += n + 1u; s < stop; s++) {
                char c = *s == '+' ? ' ' : *s;
                if (c == '%') {
                    int h = stop - s > 2 ? hex(s[1]) : -1;
                    int l = stop - s > 2 ? hex(s[2]) : -1;
                    if (h < 0 || l < 0 || (h | l) == 0) {
                        return false;
                    }
                    c = (char)(h * 16 + l);
                    s += 2;
                }
                if (w + 1u >= size) {
                    return false;
                }
                out[w++] = c;
            }
            out[w] = '\0';
            return true;
        }
        s = stop + 1;
    }
    return false;
}
