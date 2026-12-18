/* Host tests of the HTTP request parser: nominal cases, truncation, random input. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "http_parse.h"

static int s_failed;

#define CHECK(c) \
    do { if (!(c)) { printf("FAIL  %s:%d %s\n", __FILE__, __LINE__, #c); s_failed++; } } while (0)

/* Exact size allocation, so that the sanitizer sees any access out of bounds */
static int parse(const char *text, size_t len, size_t capacity, http_request_t *req, char **copy)
{
    *copy = malloc(len ? len : 1);
    memcpy(*copy, text, len);
    return http_parse(*copy, len, capacity, req);
}

static int status(const char *text)
{
    http_request_t req;
    char *copy;
    int r = parse(text, strlen(text), 256, &req, &copy);
    free(copy);
    return r;
}

int main(void)
{
    static const char post[] = "POST /api/audio?x=1 HTTP/1.1\r\nHost: a\r\ncontent-LENGTH:  14 \r\n"
                               "X-RTP-DAC: 1\r\n\r\nch=1&volume=50";
    const size_t n = sizeof(post) - 1;
    http_request_t req;
    char *copy, v[8];

    CHECK(parse(post, n, 256, &req, &copy) == (int)n);
    CHECK(req.method == HTTP_POST && req.keep_alive && req.trusted);
    CHECK(strcmp(req.path, "/api/audio") == 0 && strcmp(req.query, "x=1") == 0);
    CHECK(req.body_len == 14 && http_param(req.body, req.body_len, "volume", v, sizeof(v)) &&
          strcmp(v, "50") == 0);
    free(copy);

    /* Any truncated request is incomplete, and left untouched */
    for (size_t i = 0; i < n; i++) {
        CHECK(parse(post, i, 256, &req, &copy) == 0);
        CHECK(memcmp(copy, post, i) == 0);
        free(copy);
    }

    /* Only the first of two requests is used */
    static const char two[] = "GET / HTTP/1.1\r\n\r\nGET /b HTTP/1.1\r\n\r\n";
    CHECK(status(two) == 18);
    CHECK(status("GET / HTTP/1.1\r\n\r\n") == 18);

    CHECK(parse("GET /?a HTTP/1.0\r\nConnection: Close\r\n\r\n", 39, 256, &req, &copy) == 39);
    CHECK(!req.keep_alive && !req.trusted && strcmp(req.query, "a") == 0);
    free(copy);
    CHECK(parse("PUT / HTTP/1.1\r\n\r\n", 18, 256, &req, &copy) == 18 && req.method == HTTP_OTHER);
    free(copy);

    CHECK(status("\r\n\r\n") == -400);
    CHECK(status("GET\r\n\r\n") == -400);
    CHECK(status("GET /\r\n\r\n") == -400);
    CHECK(status("GET x HTTP/1.1\r\n\r\n") == -400);
    CHECK(status("GET / HTTP/2\r\n\r\n") == -400);
    CHECK(status("GET / HTTP/1.1\r\nbad\r\n\r\n") == -400);
    CHECK(status("GET / HTTP/1.1\r\nContent-Length: -1\r\n\r\n") == -400);
    CHECK(status("GET / HTTP/1.1\r\nContent-Length:\r\n\r\n") == -400);
    CHECK(status("GET / HTTP/1.1\r\nContent-Length: 300\r\n\r\n") == -413);
    CHECK(status("GET / HTTP/1.1\r\nContent-Length: 99999999999999\r\n\r\n") == -413);
    CHECK(status("GET / HTTP/1.1\r\nTransfer-Encoding: chunked\r\n\r\n") == -501);
    CHECK(parse(post, 40, 40, &req, &copy) == -431);
    free(copy);

    static const char p[] = "group=239%2E1.2.3&a=&bad=%4&nul=%00&long=12345678&ab=x+y";
    char g[16];
    CHECK(http_param(p, sizeof(p) - 1, "group", g, sizeof(g)) && strcmp(g, "239.1.2.3") == 0);
    CHECK(http_param(p, sizeof(p) - 1, "a", v, sizeof(v)) && v[0] == '\0');
    CHECK(http_param(p, sizeof(p) - 1, "ab", v, sizeof(v)) && strcmp(v, "x y") == 0);
    CHECK(!http_param(p, sizeof(p) - 1, "b", v, sizeof(v)));
    CHECK(!http_param(p, sizeof(p) - 1, "bad", v, sizeof(v)));
    CHECK(!http_param(p, sizeof(p) - 1, "nul", v, sizeof(v)));
    CHECK(!http_param(p, sizeof(p) - 1, "long", v, sizeof(v)));
    CHECK(!http_param(p, 0, "a", v, sizeof(v)));

    /* Random damage: any result is fine, the sanitizers check the accesses */
    srand(1);
    for (int i = 0; i < 200000; i++) {
        char text[sizeof(post)];
        static const char set[] = " \r\n:/?&=%0aZ\xff";
        memcpy(text, post, sizeof(post));
        for (int k = rand() % 6; k >= 0; k--) {
            text[(size_t)rand() % n] = set[(size_t)rand() % (sizeof(set) - 1)];
        }
        size_t len = (size_t)rand() % (n + 1);
        int r = parse(text, len, 64 + (size_t)rand() % 128, &req, &copy);
        CHECK(r <= (int)len);
        if (r > 0) {
            CHECK(strlen(req.path) + strlen(req.query) < len);
            (void)http_param(req.query, strlen(req.query), "x", v, sizeof(v));
            (void)http_param(req.body, req.body_len, "volume", v, sizeof(v));
        }
        free(copy);
    }

    printf(s_failed ? "HTTP parser: %d failures\n" : "HTTP parser: ok\n", s_failed);
    return s_failed != 0;
}
