/*
 * HTTP server on the lwIP raw API.
 *
 * lwIP callbacks only copy received bytes and queue ready responses. Requests are
 * parsed and answered by a task of the lowest priority, without the lwIP core lock:
 * an RTP packet never waits for them.
 */
#ifndef WEB_SERVER_H
#define WEB_SERVER_H

/* Call after net_init(), before the scheduler starts. */
void web_init(void);

#endif
