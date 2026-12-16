/* httpd.c - minimal HTTP/1.1 server over the br_http_io bridge.
 *
 * Mirrors the esp_http_server semantics used by c3dash handlers:
 *  - request line + query string parsing (httpd_query_key_value style)
 *  - Content-Length body streaming via body_recv()
 *  - chunked transfer streaming via resp_send_chunk()
 * One connection serves exactly one request (Connection: close), which is
 * plenty for a LAN dashboard and keeps the state machine tiny.
 *
 * Fully non-blocking: http_serve_one() is re-entrant.  After dispatching
 * a handler, if the response body is still being sent (s_send.active),
 * subsequent calls resume sending without re-parsing headers.  Each pass
 * sends at most one TCP segment (~1460 bytes) so app_poll() stays fast.
 */
#include <stdio.h>
#include <string.h>
#include <stdlib.h>

#include "dash_api.h"

#include <FreeRTOS.h>
#include <task.h>

#define REQ_HDR_MAX   16384

/* per-boot dedup for http errors: only first occurrence of each distinct
 * error is logged to normal log once per distinct key. 8 slots is plenty. */
static char http_seen[8][48];
static uint8_t http_seen_n = 0;
static bool http_log_unique(const char *key) {
    for (uint8_t i = 0; i < http_seen_n; i++) {
        if (!strcmp(http_seen[i], key)) return false;
    }
    if (http_seen_n < 8) {
        strncpy(http_seen[http_seen_n], key, sizeof(http_seen[0])-1);
        http_seen[http_seen_n][sizeof(http_seen[0])-1] = '\0';
        http_seen_n++;
    }
    return true;
}

/* ------------------------------------------------------------------ */
/* helpers                                                             */
/* ------------------------------------------------------------------ */

static int hexval(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static void url_decode(char *s)
{
    char *o = s;
    while (*s) {
        if (*s == '%' && hexval(s[1]) >= 0 && hexval(s[2]) >= 0) {
            *o++ = (char)(hexval(s[1]) << 4 | hexval(s[2]));
            s += 3;
        } else if (*s == '+') {
            *o++ = ' ';
            s++;
        } else {
            *o++ = *s++;
        }
    }
    *o = '\0';
}

int query_key(const http_req_t *req, const char *key, char *val, size_t val_size)
{
    const char *q = req->query;
    size_t klen = strlen(key);
    while (*q) {
        const char *eq = strchr(q, '=');
        const char *amp = strchr(q, '&');
        if (!amp) amp = q + strlen(q);
        if (eq && eq < amp) {
            size_t nk = (size_t)(eq - q);
            if (nk == klen && strncasecmp(q, key, klen) == 0) {
                size_t vl = (size_t)(amp - eq - 1);
                if (vl >= val_size) vl = val_size - 1;
                memcpy(val, eq + 1, vl);
                val[vl] = '\0';
                url_decode(val);
                return 0;
            }
        }
        if (!*amp) break;
        q = amp + 1;
    }
    return -1;
}

/* ------------------------------------------------------------------ */
/* non-blocking send with persistent state                             */
/* ------------------------------------------------------------------ */

/* Persistent send state for incremental sending across passes.
 * io_send() sends at most one TCP segment (~1460 bytes) per call.
 * resp_send_poll() tracks how much of (data,len) has been sent. */
#define SEND_TIMEOUT_MS 10000  /* give up if no progress for 10s */

static struct {
    const char *data;   /* stable pointer (flash, static, or heap) */
    size_t len;         /* total length */
    size_t pos;         /* bytes already sent/buffered */
    uint32_t deadline;  /* millis() deadline — no progress = close */
    bool active;        /* send in progress */
} s_send;

static void send_reset(void) { s_send.active = false; }

/* Expose send-active state so io_send() can skip the connected() check
 * during a multi-segment body send (avoids redundant AT+CIPSTATUS). */
bool http_send_active(void) { return s_send.active; }

/* Continue an in-progress send.  Returns:
 *  1 = all data sent
 *  0 = would block (retry next pass)
 * -1 = connection dead */
static int resp_send_poll(http_req_t *req)
{
    if (!s_send.active) return 1;

    /* If no progress for SEND_TIMEOUT_MS, kill the connection */
    if ((int32_t)(br_millis() - s_send.deadline) >= 0) {
        if (http_log_unique("send timeout")) LOGW("http", "send timeout");
        s_send.active = false;
        return -1;
    }

    const char *data = s_send.data + s_send.pos;
    size_t len = s_send.len - s_send.pos;

    size_t sent = req->io->send(data, len, req->ud);
    if (sent == 0) {
        /* io_send returns 0 when:
         *  - not connected (instant)
         *  - buffer drain timed out (10s stall)
         *  - new data buffered for next drain (progress made)
         * In all cases we retry next pass; the deadline will
         * eventually close the connection if truly dead. */
        return 0;
    }

    s_send.pos += sent;
    s_send.deadline = br_millis() + SEND_TIMEOUT_MS; /* reset deadline on progress */
    if (s_send.pos >= s_send.len) {
        s_send.active = false;
        return 1;
    }
    return 0;
}

/* ------------------------------------------------------------------ */
/* response helpers                                                    */
/* ------------------------------------------------------------------ */

void resp_set_type(http_req_t *req, const char *ctype)
{
    snprintf(req->ctype, sizeof(req->ctype), "%s", ctype);
}

void resp_set_status(http_req_t *req, const char *status)
{
    req->status = status;
}

/* Send HTTP headers (always small enough for one TCP segment).
 * Returns true on success, false on error. */
static bool resp_send_hdr(http_req_t *req, long content_len)
{
    char hdr[320];
    int n = snprintf(hdr, sizeof(hdr),
                     "HTTP/1.1 %s\r\n"
                     "Content-Type: %s\r\n"
                     "%s"
                     "Content-Length: %ld\r\n"
                     "Cache-Control: no-store\r\n"
                     "Access-Control-Allow-Origin: *\r\n"
                     "Connection: close\r\n"
                     "\r\n",
                     req->status ? req->status : "200 OK",
                     req->ctype[0] ? req->ctype : "text/plain",
                     req->extra_hdr,
                     content_len);
    size_t sent = req->io->send(hdr, (size_t)n, req->ud);
    return sent == (size_t)n;
}

static bool resp_start_chunked(http_req_t *req)
{
    if (req->hdr_sent) return true;
    char hdr[320];
    int n = snprintf(hdr, sizeof(hdr),
                     "HTTP/1.1 %s\r\n"
                     "Content-Type: %s\r\n"
                     "%s"
                     "Transfer-Encoding: chunked\r\n"
                     "Connection: close\r\n"
                     "Cache-Control: no-store\r\n"
                     "Access-Control-Allow-Origin: *\r\n"
                     "\r\n",
                     req->status ? req->status : "200 OK",
                     req->ctype[0] ? req->ctype : "application/octet-stream",
                     req->extra_hdr);
    req->chunked = true;
    req->hdr_sent = true;
    size_t sent = req->io->send(hdr, (size_t)n, req->ud);
    return sent == (size_t)n;
}

int resp_send_chunk(http_req_t *req, const char *data, ssize_t len)
{
    if (!data) {
        if (!req->hdr_sent) resp_start_chunked(req);
        size_t sent = req->io->send("0\r\n\r\n", 5, req->ud);
        return sent == 5 ? 0 : -1;
    }
    if (len < 0) len = (ssize_t)strlen(data);
    if (!resp_start_chunked(req)) return -1;

    char pre[16];
    int pn = snprintf(pre, sizeof(pre), "%zx\r\n", (size_t)len);
    if (req->io->send(pre, (size_t)pn, req->ud) < (size_t)pn) return -1;
    if (req->io->send(data, (size_t)len, req->ud) < (size_t)len) return -1;
    if (req->io->send("\r\n", 2, req->ud) < 2) return -1;
    return 0;
}

/* Queue a complete response (headers + body) for non-blocking send.
 * Headers are small and always complete in one io_send() call.
 * Large bodies are sent incrementally across multiple passes via s_send.
 * Returns 0 on success, -1 on connection error. */
int resp_send(http_req_t *req, const char *data, ssize_t len)
{
    if (len < 0) len = (ssize_t)strlen(data);
    if (req->hdr_sent) {
        /* Already streaming chunked — just send final data as one chunk */
        size_t sent = req->io->send(data, (size_t)len, req->ud);
        return sent == (size_t)len ? 0 : -1;
    }
    if (!resp_send_hdr(req, len)) return -1;
    req->hdr_sent = true;
    if (len > 0) {
        /* Start non-blocking body send */
        s_send.data = data;
        s_send.len = (size_t)len;
        s_send.pos = 0;
        s_send.deadline = br_millis() + SEND_TIMEOUT_MS;
        s_send.active = true;
    }
    return 0;
}

int resp_redirect(http_req_t *req, const char *loc)
{
    if (req->hdr_sent) return -1;
    char hdr[192];
    int n = snprintf(hdr, sizeof(hdr),
                     "HTTP/1.1 302 Found\r\nLocation: %s\r\n"
                     "Content-Length: 0\r\nConnection: close\r\n\r\n", loc);
    size_t sent = req->io->send(hdr, (size_t)n, req->ud);
    return sent == (size_t)n ? 0 : -1;
}

/* ------------------------------------------------------------------ */
/* body streaming                                                      */
/* ------------------------------------------------------------------ */

int body_recv(http_req_t *req, char *buf, size_t maxlen)
{
    /* serve bytes that arrived together with the headers first */
    if (req->pre_len > 0) {
        size_t n = (size_t)req->pre_len < maxlen ? (size_t)req->pre_len : maxlen;
        memcpy(buf, req->pre, n);
        req->pre += n;
        req->pre_len -= (int)n;
        req->body_remaining -= (long)n;
        return (int)n;
    }
    if (req->body_remaining <= 0) return 0;
    size_t want = (size_t)req->body_remaining < maxlen
                      ? (size_t)req->body_remaining : maxlen;
    int n = req->io->recv(buf, want, req->ud);
    if (n == -2) return 0;  /* would block, caller retries */
    if (n <= 0) return n < 0 ? -1 : 0;
    req->body_remaining -= n;
    return n;
}

/* ------------------------------------------------------------------ */
/* request parsing (non-blocking)                                      */
/* ------------------------------------------------------------------ */

static int method_from_str(const char *m)
{
    if (!strcmp(m, "GET")) return HTTP_GET;
    if (!strcmp(m, "POST")) return HTTP_POST;
    if (!strcmp(m, "PUT")) return HTTP_PUT;
    if (!strcmp(m, "DELETE")) return HTTP_DELETE;
    if (!strcmp(m, "HEAD")) return HTTP_GET;
    return 0;
}

/* Persistent header-read state across calls. */
static struct {
    char buf[REQ_HDR_MAX];
    size_t used;
    size_t body_off;
    bool done;
} s_hdr;

void http_reset(void)
{
    s_hdr.used = 0;
    s_hdr.done = false;
    send_reset();
}

/* find line [start,end) terminated by \r\n or \n; updates pos past it */
static const char *find_line(const char *p, const char *end,
                             const char **line, size_t *len)
{
    if (p >= end) return NULL;
    const char *nl = memchr(p, '\n', (size_t)(end - p));
    if (!nl) return NULL;
    const char *cr = (nl > p && nl[-1] == '\r') ? nl - 1 : nl;
    *line = p;
    *len = (size_t)(cr - p);
    return nl + 1;
}

/* Non-blocking header accumulation.
 * Returns: >0 = headers complete (body_off set), -2 = would block (retry next pass),
 *          -1 = error (too large or connection closed). */
static int read_headers_poll(const struct http_io *io, void *ud)
{
    if (s_hdr.done) return (int)s_hdr.used;

    while (s_hdr.used < sizeof(s_hdr.buf) - 1) {
        int n = io->recv(s_hdr.buf + s_hdr.used,
                         sizeof(s_hdr.buf) - 1 - s_hdr.used, ud);
        if (n == -2) {
            return -2;  /* would block — caller returns to main loop */
        }
        if (n <= 0) return -1;
        size_t scan_from = s_hdr.used > 3 ? s_hdr.used - 3 : 0;
        s_hdr.used += (size_t)n;
        for (size_t i = scan_from; i + 3 < s_hdr.used; i++) {
            if (s_hdr.buf[i] == '\r' && s_hdr.buf[i + 1] == '\n' &&
                s_hdr.buf[i + 2] == '\r' && s_hdr.buf[i + 3] == '\n') {
                s_hdr.body_off = i + 4;
                s_hdr.done = true;
                return (int)s_hdr.used;
            }
        }
    }
    return -1;  /* header too large */
}

/* ------------------------------------------------------------------ */
/* re-entrant HTTP serve                                               */
/* ------------------------------------------------------------------ */

void http_serve_one(const struct http_io *io, void *ud)
{
    /* ---- resume path: response body still being sent ---- */
    if (s_send.active) {
        int rc = resp_send_poll(&(http_req_t){ .io = io, .ud = ud });
        if (rc == 1) {
            /* All done — close connection */
            io->stop(ud);
            http_reset();
        } else if (rc == -1) {
            /* Send timed out — close connection */
            io->stop(ud);
            http_reset();
        }
        /* rc == 0: would block, retry next pass */
        return;
    }

    /* ---- fresh path: parse headers + dispatch handler ---- */
    int total = read_headers_poll(io, ud);
    if (total == -2) return;         /* would block — retry next pass */
    if (total <= 0) {
        if (total < 0) {
            if (http_log_unique("431 hdr too large")) LOGW("http", "431 hdr too large");
            io->send("HTTP/1.1 431 Request Header Fields Too Large\r\nContent-Length: 0\r\nConnection: close\r\n\r\n", 82, ud);
        } else {
            if (http_log_unique("hdr read timeout")) LOGW("http", "hdr read timeout");
        }
        io->stop(ud);
        http_reset();
        return;
    }
    const char *hend = s_hdr.buf + s_hdr.body_off;   /* end of headers */

    /* Phase 2: parse request + dispatch handler (CPU-only, instant) */
    http_req_t req;
    memset(&req, 0, sizeof(req));
    req.io = io;
    req.ud = ud;
    req.status = NULL;
    snprintf(req.ctype, sizeof(req.ctype), "text/plain");

    /* request line: METHOD SP TARGET SP VERSION */
    const char *line;
    size_t llen;
    const char *next = find_line(s_hdr.buf, hend, &line, &llen);
    if (!next) { io->stop(ud); http_reset(); return; }

    char target[512];
    char method_s[8] = "";
    {
        const char *sp1 = memchr(line, ' ', llen);
        if (!sp1) { io->stop(ud); http_reset(); return; }
        size_t ml = (size_t)(sp1 - line);
        if (ml >= sizeof(method_s)) ml = sizeof(method_s) - 1;
        memcpy(method_s, line, ml);
        method_s[ml] = '\0';

        const char *tgt = sp1 + 1;
        size_t tl = llen - ml - 1;
        const char *sp2 = memchr(tgt, ' ', tl);
        if (sp2) tl = (size_t)(sp2 - tgt);
        if (tl >= sizeof(target)) tl = sizeof(target) - 1;
        memcpy(target, tgt, tl);
        target[tl] = '\0';
    }

    req.method = method_from_str(method_s);
    if (!req.method || !target[0]) {
        if (http_log_unique("400")) LOGW("http", "400 %s %s", method_s, target);
        io->send("HTTP/1.1 400 Bad Request\r\nContent-Length: 0\r\n\r\n",
                 49, ud);
        io->stop(ud);
        http_reset();
        return;
    }

    /* split target into path + query */
    char *qmark = strchr(target, '?');
    if (qmark) {
        *qmark = '\0';
        snprintf(req.query, sizeof(req.query), "%s", qmark + 1);
        url_decode(req.query);
    }
    snprintf(req.uri, sizeof(req.uri), "%s", target);

    /* header fields: only Content-Length matters here */
    for (const char *p = next;;) {
        const char *hl;
        size_t hlen;
        p = find_line(p, hend, &hl, &hlen);
        if (!p || hlen == 0) break;
        if (hlen > 15 && strncasecmp(hl, "Content-Length:", 15) == 0)
            req.content_len = strtol(hl + 15, NULL, 10);
    }

    req.body_remaining = req.content_len;

    /* bytes of the body already read with the headers live in the
     * static buf; hand them to the request before socket reads */
    if (total > (int)s_hdr.body_off) {
        req.pre = s_hdr.buf + s_hdr.body_off;
        req.pre_len = total - (int)s_hdr.body_off;
    }

    http_reset();
    routes_dispatch(&req);

    /* If the handler started a non-blocking send (s_send.active),
     * DON'T close the connection — subsequent passes will resume it. */
    if (s_send.active) return;

    io->stop(ud);
}
