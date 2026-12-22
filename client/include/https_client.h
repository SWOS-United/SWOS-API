/*
 * https_client.h -- HTTPS requests (SWOS United; native SDL builds with netplay, SWOS_HTTPS).
 *
 * For swos.swosunited.com's API: the account log-in, the rankings, the leagues, the match
 * results (src/online_account_united.c, src/united_api.c). mbedTLS (third_party/mbedtls, built
 * by fork.mk) over a plain socket, the server's certificate checked against the CA list beside
 * the game (cacert.pem, Mozilla's, from curl.se) and the host name -- SWOS 2020 ran curl with
 * --insecure and checked neither.
 *
 * A connection is kept after its reply and the next request to that server takes it.
 *
 * BLOCKING: a request takes as long as the network does. Call it from a thread of its own,
 * never the menu's (Https_StartAsync does that).
 */
#ifndef HTTPS_CLIENT_H
#define HTTPS_CLIENT_H

#include "swos_types.h"

typedef struct {
    int32_t  status;            /* the HTTP status (200 ...), or < 0: did not get one (HTTPS_E*) */
    char    *body;              /* the reply's body, NUL-terminated (free with Https_Free); 0 none */
    uint32_t length;
} HttpsReply;

enum {
    HTTPS_ENET    = -1,         /* could not connect */
    HTTPS_ETLS    = -2,         /* the TLS handshake failed: no secure connection */
    HTTPS_ECERT   = -3,         /* the server's certificate did not check out */
    HTTPS_EPROTO  = -4,         /* not an HTTP reply we understand */
    HTTPS_ENOCA   = -5,         /* no CA list (cacert.pem) to check certificates with */
    HTTPS_EDROPPED = -6,        /* (Https_TakeAsync) a reply left uncollected so long it was let go */
};

/* GET (form 0) or POST (form: "a=1&b=2", sent as application/x-www-form-urlencoded; one that
 * starts with '{' as application/json) `url`
 * ("https://host/path?query"); follows up to three redirects. Fills *reply; 0 if a reply came
 * (reply->status says what it was), else the HTTPS_E* in reply->status too. */
int32_t Https_Request(const char *url, const char *form, HttpsReply *reply);
void    Https_Free(HttpsReply *reply);
/* A file POSTed as a form's file field (multipart/form-data: `field`, `filename`, data[size] --
 * any bytes), as `curl --form field=@file url` sends it. As Https_Request. */
int32_t Https_Upload(const char *url, const char *field, const char *filename, const void *data, uint32_t size,
                     HttpsReply *reply);

/* A form value, percent-encoded (RFC 3986's unreserved left as they are) into out[cap]. */
void    Https_Escape(const char *in, char *out, uint32_t cap);

/* `count` GETs at once, each on a thread of its own (six at a time), back when all are in:
 * replies[i] is urls[i]'s, each as Https_Request fills it (free each with Https_Free). For a
 * screen that needs several answers before it can show anything: together they take as long as
 * the slowest, not as their sum. BLOCKING like Https_Request. */
void    Https_RequestMany(const char *const *urls, int32_t count, HttpsReply *replies);

/* The same request on a thread of its own, four at a time. Start it, keep its ticket, and Take with
 * the ticket each frame until it is not 0: 1 done, *reply filled (the caller frees it). 0 from
 * Start: started, *ticket set; 1: all four threads are busy (try again later).
 * A reply its caller has not taken when another request wants its thread -- a screen left before
 * its answer came -- is set aside under its ticket, never lost, the thread free again: a screen
 * that comes back takes it still. Only of more than four set aside is the oldest let go; its
 * ticket then Takes HTTPS_EDROPPED (as for a ticket never given). */
int32_t Https_StartAsync(const char *url, const char *form, uint32_t *ticket);
int32_t Https_TakeAsync(uint32_t ticket, HttpsReply *reply);
/* How far the reply now being read has come, for a progress bar: its bytes so far, and how many
 * it will be once the server has said so (0: not known yet, or never said). */
void    Https_Progress(uint32_t *got, uint32_t *total);

#endif /* HTTPS_CLIENT_H */
