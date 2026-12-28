/*
 * https_client.c -- HTTPS requests over mbedTLS (include/https_client.h). SWOS United.
 */
#include "https_client.h"

/* (The web build: https_client_web.c, the browser's fetch.) */
#if defined(SWOS_SDL_BUILD) && defined(SWOS_HTTPS) && !defined(__EMSCRIPTEN__)

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <SDL.h>

#include "mbedtls/ctr_drbg.h"
#include "mbedtls/entropy.h"
#include "mbedtls/net_sockets.h"
#include "mbedtls/ssl.h"
#include "mbedtls/threading.h"
#include "mbedtls/x509_crt.h"
#include "psa/crypto.h"
#include "swos_io.h"            /* swos_data_path: cacert.pem beside the game, or in its assets */
#include "miniz_swos.h"         /* (the game's miniz: a reply sent gzip-compressed) */

/* (MAX_REPLY: 4 MB until 2026-12-07 -- a world's package is 4.4 MB and came cut off) */
enum { MAX_REPLY = 64 << 20, MAX_REDIRECTS = 3, TIMEOUT_MS = 15000 };

/* How far the reply being read has come (Https_Progress): its bytes so far and, once its head
 * says so (Content-Length), how many it will be -- 0 unknown. Written by the reading thread. */
static volatile uint32_t s_progressGot, s_progressTotal;

static const char *const kUserAgent = "SWOSUnited/1";

/* "https://host[:port]/path" -> host, port, path. 0 ok. */
static int32_t split_url(const char *url, char *host, uint32_t hostCap, char *port, uint32_t portCap,
                         const char **path)
{
    const char *h, *end, *colon;
    uint32_t n;
    if (strncmp(url, "https://", 8) != 0)
        return -1;
    h = url + 8;
    end = strchr(h, '/');
    if (!end)
        end = h + strlen(h);
    colon = memchr(h, ':', (size_t)(end - h));
    n = (uint32_t)((colon ? colon : end) - h);
    if (n == 0 || n >= hostCap)
        return -1;
    memcpy(host, h, n);
    host[n] = 0;
    if (colon) {
        n = (uint32_t)(end - colon - 1);
        if (n == 0 || n >= portCap)
            return -1;
        memcpy(port, colon + 1, n);
        port[n] = 0;
    } else {
        snprintf(port, portCap, "443");
    }
    *path = *end ? end : "/";
    return 0;
}

/* ---- mbedTLS on several threads ----
 * Requests run on threads of their own (the log-in, the ticker, the teams, the outbox, an
 * update...), often several at once. mbedTLS keeps global state -- the PSA layer's key slots and
 * its random generator, which a TLS connection uses -- so it is built with MBEDTLS_THREADING_C,
 * its mutexes SDL's (threading_alt.h), and everything global is set up once, under a lock,
 * before the first request: the mutex functions, psa_crypto_init, the CA list. Until
 * 2026-12-15 psaReady and the CA list's lock were made by whichever thread came first, with
 * nothing between two that came together -- and the key slots had no lock at all. (A start-up
 * whose download failed while others ran ended in a double free once in some thirty test runs:
 * what such a race does.) */
static void sdl_mutex_init(mbedtls_threading_mutex_t *m) { m->mutex = SDL_CreateMutex(); }
static void sdl_mutex_free(mbedtls_threading_mutex_t *m)
{
    if (m->mutex)
        SDL_DestroyMutex((SDL_mutex *)m->mutex);
    m->mutex = NULL;
}
static int sdl_mutex_lock(mbedtls_threading_mutex_t *m)
{
    return m->mutex && SDL_LockMutex((SDL_mutex *)m->mutex) == 0 ? 0 : MBEDTLS_ERR_THREADING_BAD_INPUT_DATA;
}
static int sdl_mutex_unlock(mbedtls_threading_mutex_t *m)
{
    return m->mutex && SDL_UnlockMutex((SDL_mutex *)m->mutex) == 0 ? 0 : MBEDTLS_ERR_THREADING_BAD_INPUT_DATA;
}

static SDL_SpinLock s_setupSpin;        /* (needs no making: guards the making of s_setupLock) */
static SDL_mutex   *s_setupLock;
static int32_t      s_tlsReady;         /* 1 ready, -1 psa_crypto_init failed */

static SDL_mutex *setup_lock(void)
{
    SDL_AtomicLock(&s_setupSpin);
    if (!s_setupLock)
        s_setupLock = SDL_CreateMutex();
    SDL_AtomicUnlock(&s_setupSpin);
    return s_setupLock;
}

/* mbedTLS's mutexes and the PSA layer (TLS 1.3 in mbedTLS 3.x needs it): once, by the first
 * request, whichever thread it is on. 1 ready. */
static int32_t tls_ready(void)
{
    SDL_mutex *lock = setup_lock();
    SDL_LockMutex(lock);
    if (!s_tlsReady) {
        mbedtls_threading_set_alt(sdl_mutex_init, sdl_mutex_free, sdl_mutex_lock, sdl_mutex_unlock);
        s_tlsReady = psa_crypto_init() == PSA_SUCCESS ? 1 : -1;
    }
    SDL_UnlockMutex(lock);
    return s_tlsReady > 0;
}

/* The CA list: loaded once. */
static mbedtls_x509_crt s_ca;
static int32_t s_caLoaded;              /* 1 loaded, -1 could not be */

static int32_t ca_list(void)
{
    SDL_mutex *lock = setup_lock();
    SDL_LockMutex(lock);
    if (!s_caLoaded) {
        char path[1024];
        mbedtls_x509_crt_init(&s_ca);
        swos_data_path("cacert.pem", path, sizeof path);
        s_caLoaded = mbedtls_x509_crt_parse_file(&s_ca, path) >= 0 ? 1 : -1;
        if (s_caLoaded < 0)                 /* (beside the game: the working directory, bin/) */
            s_caLoaded = mbedtls_x509_crt_parse_file(&s_ca, "cacert.pem") >= 0 ? 1 : -1;
        if (s_caLoaded < 0)
            fprintf(stderr, "[https] no CA list at %s: certificates cannot be checked\n", path);
    }
    SDL_UnlockMutex(lock);
    return s_caLoaded > 0;
}

static int32_t header(const char *head, const char *name, char *out, uint32_t cap)
{
    const uint32_t nl = (uint32_t)strlen(name);
    const char *p = head;
    while ((p = strstr(p, "\r\n")) != NULL) {
        p += 2;
        if (SDL_strncasecmp(p, name, nl) == 0 && p[nl] == ':') {
            const char *v = p + nl + 1, *e;
            uint32_t n;
            while (*v == ' ')
                v++;
            e = strstr(v, "\r\n");
            n = (uint32_t)(e ? e - v : (long)strlen(v));
            if (n >= cap)
                n = cap - 1;
            memcpy(out, v, n);
            out[n] = 0;
            return 1;
        }
    }
    return 0;
}

/* ---- connections, kept ----
 * A request used to resolve the name, connect, run the whole TLS handshake, say `Connection:
 * close` and throw all of it away: 0.05 s of every 0.3 s request to the site, and a second and
 * third request to the same server paid it again. A connection is now kept after its reply and
 * the next request to that server takes it (measured 2026-12-21: 0.20 s instead of 0.30).
 *
 * Kept for kIdleMs at most: the site's server closes an idle connection after about a minute
 * (50 s still answered, 100 s did not), and one it has closed is only found out by using it. So
 * a GET that gets nothing at all back on a kept connection is sent once more on a new one. A
 * POST never rides a kept connection: one that the server had closed could not be told from one
 * whose request arrived and whose answer was lost, and a result must not be reported twice. */
enum { kKept = 6, kIdleMs = 30000 };

typedef struct {
    mbedtls_net_context      net;
    mbedtls_ssl_context      ssl;
    mbedtls_ssl_config       conf;
    mbedtls_entropy_context  entropy;
    mbedtls_ctr_drbg_context drbg;
    char     host[256], port[8];
    uint32_t idleSince;
} Conn;

static Conn        *s_kept[kKept];
static SDL_mutex   *s_keptLock;

static void conn_close(Conn *c, int32_t polite)
{
    if (!c)
        return;
    if (polite)
        mbedtls_ssl_close_notify(&c->ssl);
    mbedtls_net_free(&c->net);
    mbedtls_ssl_free(&c->ssl);
    mbedtls_ssl_config_free(&c->conf);
    mbedtls_ctr_drbg_free(&c->drbg);
    mbedtls_entropy_free(&c->entropy);
    free(c);
}

static SDL_mutex *kept_lock(void)
{
    SDL_mutex *setup = setup_lock();
    SDL_LockMutex(setup);
    if (!s_keptLock)
        s_keptLock = SDL_CreateMutex();
    SDL_UnlockMutex(setup);
    return s_keptLock;
}

/* A kept connection to host:port, taken out of the list (0 none); those kept too long go. */
static Conn *conn_take(const char *host, const char *port)
{
    SDL_mutex *lock = kept_lock();
    const uint32_t now = SDL_GetTicks();
    Conn *found = NULL, *old[kKept];
    int32_t i, nOld = 0;
    SDL_LockMutex(lock);
    for (i = 0; i < kKept; i++) {
        Conn *c = s_kept[i];
        if (!c)
            continue;
        if (now - c->idleSince > kIdleMs) {
            old[nOld++] = c;
            s_kept[i] = NULL;
        } else if (!found && strcmp(c->host, host) == 0 && strcmp(c->port, port) == 0) {
            found = c;
            s_kept[i] = NULL;
        }
    }
    SDL_UnlockMutex(lock);
    for (i = 0; i < nOld; i++)
        conn_close(old[i], 1);
    return found;
}

static void conn_keep(Conn *c)
{
    SDL_mutex *lock = kept_lock();
    Conn *out = NULL;
    int32_t i, at = 0;
    c->idleSince = SDL_GetTicks();
    SDL_LockMutex(lock);
    for (i = 0; i < kKept; i++) {
        if (!s_kept[i]) { at = i; break; }
        if (s_kept[i]->idleSince < s_kept[at]->idleSince)
            at = i;                         /* (all taken: the one idle longest goes) */
    }
    out = s_kept[at];
    s_kept[at] = c;
    SDL_UnlockMutex(lock);
    conn_close(out, 1);
}

/* A new connection to host:port, its handshake done: 0 and *out, or the HTTPS_E*. */
static int32_t conn_open(const char *host, const char *port, Conn **out)
{
    Conn *c = (Conn *)calloc(1, sizeof *c);
    int32_t ret = HTTPS_ETLS;
    int r;
    if (!c)
        return HTTPS_EPROTO;
    snprintf(c->host, sizeof c->host, "%s", host);
    snprintf(c->port, sizeof c->port, "%s", port);
    mbedtls_net_init(&c->net);
    mbedtls_ssl_init(&c->ssl);
    mbedtls_ssl_config_init(&c->conf);
    mbedtls_entropy_init(&c->entropy);
    mbedtls_ctr_drbg_init(&c->drbg);

    if (mbedtls_ctr_drbg_seed(&c->drbg, mbedtls_entropy_func, &c->entropy, (const unsigned char *)kUserAgent,
                              strlen(kUserAgent)) != 0)
        goto fail;
    if (mbedtls_net_connect(&c->net, host, port, MBEDTLS_NET_PROTO_TCP) != 0) {
        /* (it closed the socket itself but left its number here: closed again by conn_close, it
         *  could be another thread's file by then) */
        mbedtls_net_init(&c->net);
        ret = HTTPS_ENET;
        goto fail;
    }
    if (mbedtls_ssl_config_defaults(&c->conf, MBEDTLS_SSL_IS_CLIENT, MBEDTLS_SSL_TRANSPORT_STREAM,
                                    MBEDTLS_SSL_PRESET_DEFAULT) != 0)
        goto fail;
    mbedtls_ssl_conf_authmode(&c->conf, MBEDTLS_SSL_VERIFY_REQUIRED);
    mbedtls_ssl_conf_ca_chain(&c->conf, &s_ca, NULL);
    mbedtls_ssl_conf_rng(&c->conf, mbedtls_ctr_drbg_random, &c->drbg);
    mbedtls_ssl_conf_read_timeout(&c->conf, TIMEOUT_MS);
    if (mbedtls_ssl_setup(&c->ssl, &c->conf) != 0 || mbedtls_ssl_set_hostname(&c->ssl, host) != 0)
        goto fail;
    mbedtls_ssl_set_bio(&c->ssl, &c->net, mbedtls_net_send, mbedtls_net_recv, mbedtls_net_recv_timeout);
    while ((r = mbedtls_ssl_handshake(&c->ssl)) != 0) {
        if (r != MBEDTLS_ERR_SSL_WANT_READ && r != MBEDTLS_ERR_SSL_WANT_WRITE) {
            ret = mbedtls_ssl_get_verify_result(&c->ssl) != 0 ? HTTPS_ECERT : HTTPS_ETLS;
            if (ret == HTTPS_ECERT)
                fprintf(stderr, "[https] %s: the certificate did not check out (%08x)\n", host,
                        (unsigned)mbedtls_ssl_get_verify_result(&c->ssl));
            goto fail;
        }
    }
    *out = c;
    return 0;
fail:
    conn_close(c, 0);
    return ret;
}

/* Has the whole chunked body come? `at` walks the chunks' heads from one call to the next (an
 * offset into buf, at a chunk's size line); 1 once the last chunk (size 0) and the blank line
 * after it are there. */
static int32_t chunks_whole(const char *buf, uint32_t n, uint32_t *at)
{
    for (;;) {
        const char *line = buf + *at, *eol;
        char *e;
        unsigned long size;
        if (*at >= n)
            return 0;
        eol = strstr(line, "\r\n");             /* (buf is NUL-terminated at n) */
        if (!eol)
            return 0;
        size = strtoul(line, &e, 16);
        if (e == line)
            return 1;                           /* (not a chunk's head: nothing more to wait for) */
        if (size == 0)
            return strstr(eol, "\r\n\r\n") != NULL;     /* (trailers, if any, end with a blank line) */
        if (size > MAX_REPLY || (uint32_t)(eol + 2 - buf) + size + 2 > n)
            return 0;
        *at = (uint32_t)(eol + 2 - buf) + (uint32_t)size + 2;
    }
}

/* One reply, and no byte past it: to its Content-Length, to the last chunk, or -- a server that
 * says neither -- until it closes. *whole: the reply ended where its head said, so the connection
 * is at a request's start again. -1: nothing usable came (*len: how many bytes did). */
static int32_t read_reply(mbedtls_ssl_context *ssl, int32_t head_only, char **out, uint32_t *len, int32_t *whole)
{
    uint32_t cap = 16384, n = 0, bodyAt = 0, want = 0, chunkAt = 0;
    int32_t headSeen = 0, chunked = 0, sized = 0;
    char *buf = (char *)malloc(cap + 1);
    *whole = 0;
    *len = 0;
    if (!buf)
        return -1;
    s_progressGot = s_progressTotal = 0;
    for (;;) {
        int r;
        if (n == cap) {
            char *b;
            if (cap >= MAX_REPLY)
                break;
            cap *= 2;
            b = (char *)realloc(buf, cap + 1);
            if (!b) {
                free(buf);
                return -1;
            }
            buf = b;
        }
        /* (never past the reply: what a kept connection sends next is the next reply's) */
        r = mbedtls_ssl_read(ssl, (unsigned char *)buf + n,
                             sized && want - n < cap - n ? want - n : cap - n);
        if (r == MBEDTLS_ERR_SSL_WANT_READ || r == MBEDTLS_ERR_SSL_WANT_WRITE ||
            r == MBEDTLS_ERR_SSL_RECEIVED_NEW_SESSION_TICKET)
            continue;
        if (r == MBEDTLS_ERR_SSL_PEER_CLOSE_NOTIFY || r == 0)
            break;
        if (r < 0) {
            if (n > 0)
                break;              /* (a server that just closes the socket: what came is the reply) */
            free(buf);
            return -1;
        }
        n += (uint32_t)r;
        *len = n;
        s_progressGot = n;
        buf[n] = 0;
        if (!headSeen) {                /* (the head is in: how long the whole reply will be) */
            char *end = strstr(buf, "\r\n\r\n"), value[64];
            int status = 0;
            if (!end)
                continue;
            headSeen = 1;
            bodyAt = (uint32_t)(end + 4 - buf);
            *end = 0;                   /* (header() reads the head alone) */
            sscanf(buf, "HTTP/%*s %d", &status);
            if (head_only || status == 204 || status == 304 || (status >= 100 && status < 200)) {
                sized = 1;
                want = bodyAt;
            } else if (header(buf, "Transfer-Encoding", value, sizeof value) &&
                       SDL_strncasecmp(value, "chunked", 7) == 0) {
                chunked = 1;
                chunkAt = bodyAt;
            } else if (header(buf, "Content-Length", value, sizeof value)) {
                const unsigned long body = strtoul(value, NULL, 10);
                if (body <= MAX_REPLY) {
                    sized = 1;
                    want = bodyAt + (uint32_t)body;
                    s_progressTotal = want;
                }
            }
            *end = '\r';
        }
        if (sized && n >= want) {
            *whole = n == want;
            break;
        }
        if (chunked && chunks_whole(buf, n, &chunkAt)) {
            *whole = 1;
            break;
        }
    }
    buf[n] = 0;
    *out = buf;
    *len = n;
    return 0;
}

/* A chunked body, in place. */
static uint32_t dechunk(char *body, uint32_t len)
{
    char *in = body, *out = body, *end = body + len;
    for (;;) {
        char *e;
        unsigned long size = strtoul(in, &e, 16);
        char *data = strstr(in, "\r\n");
        if (!data || e == in)
            break;
        data += 2;
        if (size == 0 || data + size > end)
            break;
        memmove(out, data, size);
        out += size;
        in = data + size + 2;
        if (in >= end)
            break;
    }
    *out = 0;
    return (uint32_t)(out - body);
}

static int32_t ssl_write_all(mbedtls_ssl_context *ssl, const unsigned char *p, size_t left)
{
    while (left > 0) {
        int r = mbedtls_ssl_write(ssl, p, left);
        if (r == MBEDTLS_ERR_SSL_WANT_READ || r == MBEDTLS_ERR_SSL_WANT_WRITE)
            continue;
        if (r <= 0)
            return -1;
        p += r;
        left -= (size_t)r;
    }
    return 0;
}

/* One request: GET (body NULL), or POST of body[bodyLen] as `type` -- any bytes (a file's). */
/* A gzip body (RFC 1952) made plain, in place of the reply's: its header skipped, the deflate
 * stream inflated, the length and the CRC at its end checked. An empty body is one too (20 bytes: what
 * the site sends when a row is written or deleted) -- 1 with "", as the same reply unpacked. 1 done. */
static int32_t gunzip(HttpsReply *reply)
{
    const uint8_t *in = (const uint8_t *)reply->body;
    const uint32_t n = reply->length;
    uint32_t at = 10, size, crc;
    size_t outLen;
    char *out;
    if (n < 18 || in[0] != 0x1f || in[1] != 0x8b || in[2] != 8)
        return 0;
    if (in[3] & 4) {                            /* FEXTRA */
        if (at + 2 > n)
            return 0;
        at += 2u + (uint32_t)(in[at] | in[at + 1] << 8);
    }
    if (in[3] & 8) {                            /* FNAME */
        while (at < n && in[at])
            at++;
        at++;
    }
    if (in[3] & 16) {                           /* FCOMMENT */
        while (at < n && in[at])
            at++;
        at++;
    }
    if (in[3] & 2)                              /* FHCRC */
        at += 2;
    if (at + 8 > n)
        return 0;
    crc = (uint32_t)in[n - 8] | (uint32_t)in[n - 7] << 8 | (uint32_t)in[n - 6] << 16 | (uint32_t)in[n - 5] << 24;
    size = (uint32_t)in[n - 4] | (uint32_t)in[n - 3] << 8 | (uint32_t)in[n - 2] << 16 | (uint32_t)in[n - 1] << 24;
    if (size > MAX_REPLY || (out = (char *)malloc((size_t)size + 1)) == NULL)       /* (+1: the body's NUL) */
        return 0;
    /* (into a buffer of ours: tinfl_decompress_mem_to_heap answers NULL for no bytes, as for a failure) */
    outLen = tinfl_decompress_mem_to_mem(out, size, in + at, n - at - 8, 0);
    if (outLen != size || (uint32_t)mz_crc32(MZ_CRC32_INIT, (const unsigned char *)out, outLen) != crc) {
        free(out);
        return 0;
    }
    free(reply->body);
    out[size] = 0;
    reply->body = out;
    reply->length = size;
    return 1;
}

static int32_t one_request(const char *url, const char *body, uint32_t bodyLen, const char *type, HttpsReply *reply,
                           char *location, uint32_t locationCap)
{
    char host[256], port[8], *req = NULL, *raw = NULL;
    const char *path;
    Conn *c = NULL;
    uint32_t rawLen = 0, reqLen;
    int32_t ret = HTTPS_EPROTO, whole = 0, kept, keep = 0, tries;

    location[0] = 0;
    if (split_url(url, host, sizeof host, port, sizeof port, &path) != 0)
        return HTTPS_EPROTO;
    if (!ca_list())
        return HTTPS_ENOCA;

    reqLen = (uint32_t)(strlen(path) + strlen(host) + (type ? strlen(type) : 0) + 512);
    req = (char *)malloc(reqLen);
    if (!req)
        return HTTPS_EPROTO;
    if (body)
        snprintf(req, reqLen, "POST %s HTTP/1.1\r\nHost: %s\r\nUser-Agent: %s\r\nConnection: keep-alive\r\nAccept-Encoding: gzip\r\n"
                 "Content-Type: %s\r\nContent-Length: %u\r\n\r\n",
                 path, host, kUserAgent, type, (unsigned)bodyLen);
    else
        snprintf(req, reqLen, "GET %s HTTP/1.1\r\nHost: %s\r\nUser-Agent: %s\r\nConnection: keep-alive\r\nAccept-Encoding: gzip\r\n\r\n",
                 path, host, kUserAgent);

    for (tries = 0; tries < 2; tries++) {
        c = body || tries ? NULL : conn_take(host, port);
        kept = c != NULL;
        if (!c && (ret = conn_open(host, port, &c)) != 0) {
            c = NULL;
            goto done;
        }
        ret = HTTPS_ENET;
        free(raw);
        raw = NULL;
        rawLen = 0;
        if (ssl_write_all(&c->ssl, (const unsigned char *)req, strlen(req)) == 0 &&
            (!body || ssl_write_all(&c->ssl, (const unsigned char *)body, bodyLen) == 0) &&
            read_reply(&c->ssl, 0, &raw, &rawLen, &whole) == 0 && rawLen > 0)
            break;
        /* (nothing came back on a kept connection: the server had closed it -- once more, new) */
        conn_close(c, 0);
        c = NULL;
        if (!kept || rawLen > 0)
            goto done;
    }
    if (!c)
        goto done;
    ret = HTTPS_EPROTO;
    {
        char *bodyStart = strstr(raw, "\r\n\r\n"), value[512];
        int status = 0;
        if (!bodyStart || sscanf(raw, "HTTP/%*s %d", &status) != 1)
            goto done;
        bodyStart[2] = 0;                       /* (the head ends at its last CRLF) */
        bodyStart += 4;
        reply->status = status;
        reply->length = rawLen - (uint32_t)(bodyStart - raw);
        reply->body = (char *)malloc(reply->length + 1);
        if (!reply->body)
            goto done;
        memcpy(reply->body, bodyStart, reply->length);
        reply->body[reply->length] = 0;
        if (header(raw, "Transfer-Encoding", value, sizeof value) && SDL_strncasecmp(value, "chunked", 7) == 0)
            reply->length = dechunk(reply->body, reply->length);
        /* (asked for with Accept-Encoding: a text of 640 KB comes as 90) */
        if (header(raw, "Content-Encoding", value, sizeof value) && SDL_strncasecmp(value, "gzip", 4) == 0 &&
            !gunzip(reply)) {
            Https_Free(reply);
            reply->status = 0;
            goto done;                          /* (not what it said it was: no reply understood) */
        }
        if (status >= 300 && status < 400 && header(raw, "Location", value, sizeof value))
            snprintf(location, locationCap, "%s", value);
        /* Kept only when the reply ended where its head said and the server did not say it
         * closes -- anything else, and the next reply on it could not be told from this one's rest. */
        keep = whole && !(header(raw, "Connection", value, sizeof value) && SDL_strncasecmp(value, "close", 5) == 0);
        ret = 0;
    }
done:
    if (c) {
        if (keep)
            conn_keep(c);
        else
            conn_close(c, ret == 0);
    }
    free(req);
    free(raw);
    return ret;
}

static int32_t request(const char *url, const char *body, uint32_t bodyLen, const char *type, HttpsReply *reply);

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

static int32_t request(const char *url, const char *body, uint32_t bodyLen, const char *type, HttpsReply *reply)
{
    char current[1024], location[1024];
    int32_t hop, r = HTTPS_EPROTO;

    memset(reply, 0, sizeof *reply);
    if (!tls_ready()) {
        reply->status = HTTPS_ETLS;
        return HTTPS_ETLS;
    }
    snprintf(current, sizeof current, "%s", url);
    for (hop = 0; hop <= MAX_REDIRECTS; hop++) {
        Https_Free(reply);
        r = one_request(current, body, bodyLen, type, reply, location, sizeof location);
        if (r != 0) {
            reply->status = r;
            return r;
        }
        if (!location[0])
            return 0;
        if (strncmp(location, "https://", 8) == 0) {
            snprintf(current, sizeof current, "%s", location);
        } else if (location[0] == '/') {        /* the same host */
            char host[256], port[8];
            const char *path;
            if (split_url(current, host, sizeof host, port, sizeof port, &path) != 0)
                return 0;
            snprintf(current, sizeof current, "https://%s%s%s%s", host, strcmp(port, "443") ? ":" : "",
                     strcmp(port, "443") ? port : "", location);
        } else {
            return 0;                           /* (not https: not followed) */
        }
        body = NULL;                            /* (a redirect is fetched with GET) */
    }
    return r;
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

/* ---- several GETs at once ---- */

typedef struct { const char *url; HttpsReply *reply; } ManyJob;

static int many_main(void *arg)
{
    ManyJob *j = (ManyJob *)arg;
    Https_Request(j->url, NULL, j->reply);
    return 0;
}

void Https_RequestMany(const char *const *urls, int32_t count, HttpsReply *replies)
{
    enum { kAtOnce = 6 };
    int32_t done = 0;
    while (done < count) {
        ManyJob job[kAtOnce];
        SDL_Thread *thread[kAtOnce];
        const int32_t n = count - done < kAtOnce ? count - done : kAtOnce;
        int32_t i;
        for (i = 0; i < n; i++) {
            job[i].url = urls[done + i];
            job[i].reply = &replies[done + i];
            memset(job[i].reply, 0, sizeof *job[i].reply);
            /* (the last on this thread; one that got no thread too) */
            thread[i] = i + 1 < n ? SDL_CreateThread(many_main, "https-many", &job[i]) : NULL;
            if (!thread[i])
                many_main(&job[i]);
        }
        for (i = 0; i < n; i++)
            if (thread[i])
                SDL_WaitThread(thread[i], NULL);
        done += n;
    }
}

/* ---- requests on threads of their own, kAsync at a time ---- */

enum { kAsync = 4 };
typedef struct {
    SDL_Thread  *thread;
    SDL_atomic_t done;
    char        *url, *form;
    HttpsReply   reply;
    uint32_t     ticket;                /* the running request's */
} AsyncSlot;
static AsyncSlot s_async[kAsync];
static uint32_t s_lastTicket;

/* Finished replies their callers had not taken when a thread was wanted again (a screen left
 * before its answer came: the thread stayed taken for the rest of the run, and every later request
 * -- the log-in's too -- found it busy). Kept under their tickets for the caller that comes back. */
enum { kParked = 4 };
static struct { uint32_t ticket; HttpsReply reply; } s_parked[kParked];

static int async_main(void *arg)
{
    AsyncSlot *a = (AsyncSlot *)arg;
    /* Below the game's own: a TLS handshake is some hundred ms of arithmetic on an original
     * Xbox, which at the game's priority took turns with its loop and held frames up by as
     * much (the link's round trips with them). Low, it runs while the game waits for the
     * screen, and takes longer only by what that leaves it. */
    SDL_SetThreadPriority(SDL_THREAD_PRIORITY_LOW);
    Https_Request(a->url, a->form, &a->reply);
    SDL_AtomicSet(&a->done, 1);
    return 0;
}

/* The finished request's thread joined, its reply handed out (the slot free again). */
static void async_collect(AsyncSlot *a, HttpsReply *reply)
{
    SDL_WaitThread(a->thread, NULL);
    a->thread = NULL;
    *reply = a->reply;
    memset(&a->reply, 0, sizeof a->reply);
    SDL_free(a->url);
    SDL_free(a->form);
    a->url = a->form = NULL;
    a->ticket = 0;
}

int32_t Https_StartAsync(const char *url, const char *form, uint32_t *ticket)
{
    AsyncSlot *a = NULL, *stale = NULL;
    int32_t i;
    for (i = 0; i < kAsync; i++) {
        if (!s_async[i].thread) {
            a = &s_async[i];
            break;
        }
        /* (done, not taken: the oldest of those may make room) */
        if (SDL_AtomicGet(&s_async[i].done) && (!stale || s_async[i].ticket < stale->ticket))
            stale = &s_async[i];
    }
    if (!a && stale) {
        /* (set aside for its caller, in the oldest place if all are full) */
        const uint32_t t = stale->ticket;
        int32_t at = 0;
        for (i = 0; i < kParked; i++) {
            if (!s_parked[i].ticket) { at = i; break; }
            if (s_parked[i].ticket < s_parked[at].ticket)
                at = i;
        }
        if (s_parked[at].ticket) {
            fprintf(stderr, "[https] request %u's reply never taken: let go\n", (unsigned)s_parked[at].ticket);
            Https_Free(&s_parked[at].reply);
        }
        async_collect(stale, &s_parked[at].reply);
        s_parked[at].ticket = t;
        a = stale;
    }
    if (!a)
        return 1;
    a->url  = SDL_strdup(url);
    a->form = form ? SDL_strdup(form) : NULL;
    if (++s_lastTicket == 0)
        s_lastTicket = 1;
    a->ticket = s_lastTicket;
    SDL_AtomicSet(&a->done, 0);
    a->thread = SDL_CreateThread(async_main, "https", a);
    if (!a->thread) {
        SDL_free(a->url);
        SDL_free(a->form);
        a->url = a->form = NULL;
        a->ticket = 0;
        return 1;
    }
    if (ticket)
        *ticket = a->ticket;
    return 0;
}

void Https_Progress(uint32_t *got, uint32_t *total)
{
    if (got)
        *got = s_progressGot;
    if (total)
        *total = s_progressTotal;
}

int32_t Https_TakeAsync(uint32_t ticket, HttpsReply *reply)
{
    int32_t i;
    for (i = 0; i < kAsync; i++)
        if (ticket && s_async[i].thread && s_async[i].ticket == ticket) {
            if (!SDL_AtomicGet(&s_async[i].done))
                return 0;
            async_collect(&s_async[i], reply);
            return 1;
        }
    for (i = 0; i < kParked; i++)
        if (ticket && s_parked[i].ticket == ticket) {
            *reply = s_parked[i].reply;
            memset(&s_parked[i], 0, sizeof s_parked[i]);
            return 1;
        }
    memset(reply, 0, sizeof *reply);
    reply->status = HTTPS_EDROPPED;
    return 1;
}

#endif /* SWOS_SDL_BUILD && SWOS_HTTPS && !__EMSCRIPTEN__ */
