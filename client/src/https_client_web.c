/*
 * https_client_web.c -- HTTPS requests in the web build (include/https_client.h). SWOS United.
 *
 * A browser has HTTPS of its own and no sockets to build it from: each request is the page's
 * fetch(). The same calls as the native client (https_client.c, mbedTLS over a socket), so the
 * log-in, the rankings, the leagues and the rest are unchanged above them:
 *
 *   - Https_StartAsync starts a fetch and keeps its answer under the ticket in the page
 *     (Module.swosHttps); Https_TakeAsync looks each frame and copies it in once it is there.
 *     Any number at a time (the native one runs one, on a thread -- the web build has none).
 *   - Https_Request / Https_Upload wait for theirs with emscripten_sleep: the game is built
 *     with ASYNCIFY, so the page goes on while the caller's stack waits.
 *
 * What the browser decides, not us: the certificate (no cacert.pem), redirects (followed), the
 * User-Agent (a page may not set it). A request to another host than the page's is answered
 * only if that host allows the page's origin (CORS): swos.swosunited.com's API allows
 * https://play.swosunited.com. No cookies are sent (credentials: omit): the game logs in with
 * its API key, never with the site's session.
 */
#include "https_client.h"

#if defined(SWOS_SDL_BUILD) && defined(SWOS_HTTPS) && defined(__EMSCRIPTEN__)

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <emscripten.h>

/* (as the native client's: a world's package is some MB) */
enum { MAX_REPLY = 64 << 20, TIMEOUT_MS = 60000 };

/* A request started: its answer is kept in Module.swosHttps[ticket] -- done (0/1), status (the
 * HTTP status; -1 no answer at all: the network, CORS, the timeout), data (the body's bytes),
 * got / total for the progress bar. The body goes as bytes, so a file's upload is a file's. */
EM_JS(void, web_start, (uint32_t ticket, const char *url, const void *body, uint32_t len, const char *type,
                        uint32_t timeoutMs), {
    var all = Module.swosHttps || (Module.swosHttps = {});
    var job = { done: 0, status: 0, data: null, got: 0, total: 0 };
    all[ticket] = job;
    Module.swosHttpsNow = ticket;
    var opts = { method: body ? 'POST' : 'GET', credentials: 'omit', cache: 'no-store', redirect: 'follow' };
    if (body) {
        opts.body = HEAPU8.slice(body, body + len);
        opts.headers = { 'Content-Type': UTF8ToString(type) };
    }
    var ctl = typeof AbortController !== 'undefined' ? new AbortController() : null;
    var timer = 0;
    if (ctl) {
        opts.signal = ctl.signal;
        timer = setTimeout(function () { ctl.abort(); }, timeoutMs);
    }
    var where = UTF8ToString(url);
    fetch(where, opts).then(function (r) {
        job.status = r.status;
        job.total = +(r.headers.get('Content-Length') || 0);
        if (!r.body || !r.body.getReader)
            return r.arrayBuffer().then(function (b) { var u = new Uint8Array(b); job.got = u.length; return [u]; });
        var reader = r.body.getReader(), parts = [];
        function next() {
            return reader.read().then(function (x) {
                if (x.done)
                    return parts;
                parts.push(x.value);
                job.got += x.value.length;
                return next();
            });
        }
        return next();
    }).then(function (parts) {
        var n = 0, at = 0;
        parts.forEach(function (p) { n += p.length; });
        var data = new Uint8Array(n);
        parts.forEach(function (p) { data.set(p, at); at += p.length; });
        job.data = data;
        job.done = 1;
        if (timer) clearTimeout(timer);
    }).catch(function (e) {
        console.log('[https] ' + where + ': ' + e);
        job.status = -1;
        job.data = null;
        job.done = 1;
        if (timer) clearTimeout(timer);
    });
});

/* 1 done, 0 still going, -1 no such request (taken already, or never started). */
EM_JS(int, web_done, (uint32_t ticket), {
    var j = Module.swosHttps && Module.swosHttps[ticket];
    return j ? j.done : -1;
});
EM_JS(int, web_status, (uint32_t ticket), { return Module.swosHttps[ticket].status; });
EM_JS(uint32_t, web_length, (uint32_t ticket), {
    var d = Module.swosHttps[ticket].data;
    return d ? d.length : 0;
});
/* The body into out (web_length bytes), and the request let go. */
EM_JS(void, web_take, (uint32_t ticket, void *out), {
    var d = Module.swosHttps[ticket].data;
    if (d && out)
        HEAPU8.set(d, out);
    delete Module.swosHttps[ticket];
});
/* The newest request still going: its bytes so far and its Content-Length (0: not said). */
EM_JS(void, web_progress, (uint32_t *got, uint32_t *total), {
    var j = Module.swosHttps && Module.swosHttps[Module.swosHttpsNow];
    HEAPU32[got >> 2] = j && !j.done ? j.got : 0;
    HEAPU32[total >> 2] = j && !j.done ? j.total : 0;
});

static uint32_t s_lastTicket;

static uint32_t start(const char *url, const void *body, uint32_t len, const char *type)
{
    if (++s_lastTicket == 0)
        s_lastTicket = 1;
    web_start(s_lastTicket, url, body, len, type ? type : "", TIMEOUT_MS);
    return s_lastTicket;
}

/* A finished request's answer into *reply (the request let go). 0 an answer came, else HTTPS_E*. */
static int32_t take(uint32_t ticket, HttpsReply *reply)
{
    const int32_t status = web_status(ticket);
    const uint32_t length = web_length(ticket);
    memset(reply, 0, sizeof *reply);
    if (status < 0) {
        web_take(ticket, NULL);
        reply->status = HTTPS_ENET;
        return HTTPS_ENET;
    }
    if (length > MAX_REPLY || !(reply->body = (char *)malloc((size_t)length + 1))) {
        web_take(ticket, NULL);
        reply->status = HTTPS_EPROTO;
        return HTTPS_EPROTO;
    }
    web_take(ticket, reply->body);
    reply->body[length] = 0;
    reply->length = length;
    reply->status = status;
    return 0;
}

static int32_t request(const char *url, const void *body, uint32_t len, const char *type, HttpsReply *reply)
{
    const uint32_t ticket = start(url, body, len, type);
    while (web_done(ticket) == 0)
        emscripten_sleep(10);
    return take(ticket, reply);
}

int32_t Https_Request(const char *url, const char *form, HttpsReply *reply)
{
    return request(url, form, form ? (uint32_t)strlen(form) : 0,
                   form ? (form[0] == '{' ? "application/json" : "application/x-www-form-urlencoded") : NULL, reply);
}

int32_t Https_Upload(const char *url, const char *field, const char *filename, const void *data, uint32_t size,
                     HttpsReply *reply)
{
    static const char kBoundary[] = "----SwosUnitedUpload7d3f9a2c";
    char head[512], type[96];
    const char tail[] = "\r\n------SwosUnitedUpload7d3f9a2c--\r\n";
    int32_t r;
    const int n = snprintf(head, sizeof head,
                           "--%s\r\nContent-Disposition: form-data; name=\"%s\"; filename=\"%s\"\r\n"
                           "Content-Type: application/octet-stream\r\n\r\n", kBoundary, field, filename);
    if (n <= 0 || (size_t)n >= sizeof head || strpbrk(field, "\"\r\n") || strpbrk(filename, "\"\r\n")) {
        memset(reply, 0, sizeof *reply);
        reply->status = HTTPS_EPROTO;
        return HTTPS_EPROTO;
    }
    const uint32_t total = (uint32_t)n + size + (uint32_t)(sizeof tail - 1);
    char *body = (char *)malloc(total);
    if (!body) {
        memset(reply, 0, sizeof *reply);
        reply->status = HTTPS_EPROTO;
        return HTTPS_EPROTO;
    }
    memcpy(body, head, (size_t)n);
    memcpy(body + n, data, size);
    memcpy(body + n + size, tail, sizeof tail - 1);
    snprintf(type, sizeof type, "multipart/form-data; boundary=%s", kBoundary);
    r = request(url, body, total, type, reply);
    free(body);
    return r;
}

/* (one after the other here: the browser's fetch is waited for on the game's one thread) */
void Https_RequestMany(const char *const *urls, int32_t count, HttpsReply *replies)
{
    int32_t i;
    for (i = 0; i < count; i++)
        Https_Request(urls[i], NULL, &replies[i]);
}

void Https_Free(HttpsReply *reply)
{
    free(reply->body);
    reply->body = NULL;
    reply->length = 0;
}

void Https_Escape(const char *in, char *out, uint32_t cap)
{
    static const char hex[] = "0123456789ABCDEF";
    uint32_t n = 0;
    for (; *in && n + 4 < cap; in++) {
        const unsigned char c = (unsigned char)*in;
        if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') ||
            c == '-' || c == '_' || c == '.' || c == '~') {
            out[n++] = (char)c;
        } else {
            out[n++] = '%';
            out[n++] = hex[c >> 4];
            out[n++] = hex[c & 15];
        }
    }
    out[n] = 0;
}

int32_t Https_StartAsync(const char *url, const char *form, uint32_t *ticket)
{
    const uint32_t t = start(url, form, form ? (uint32_t)strlen(form) : 0,
                             form ? (form[0] == '{' ? "application/json" : "application/x-www-form-urlencoded") : NULL);
    if (ticket)
        *ticket = t;
    return 0;
}

int32_t Https_TakeAsync(uint32_t ticket, HttpsReply *reply)
{
    const int done = ticket ? web_done(ticket) : -1;
    if (done == 0)
        return 0;
    if (done < 0) {
        memset(reply, 0, sizeof *reply);
        reply->status = HTTPS_EDROPPED;
        return 1;
    }
    take(ticket, reply);
    return 1;
}

void Https_Progress(uint32_t *got, uint32_t *total)
{
    uint32_t g = 0, t = 0;
    web_progress(&g, &t);
    if (got)
        *got = g;
    if (total)
        *total = t;
}

#endif /* SWOS_SDL_BUILD && SWOS_HTTPS && __EMSCRIPTEN__ */
