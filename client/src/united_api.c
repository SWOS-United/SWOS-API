/*
 * united_api.c -- SWOS United's online API, the game's side (include/united_api.h): the two
 * sites' addresses, their JSON and XML answers, and the log-in and its session. Part of SWOS-API's
 * client (client/README.md); SWOS United builds it from its submodule (fork.mk, fork.cmake).
 */
/* SDL builds only: the accounts, the rankings and the leagues are SWOS United's online play,
 * which the Amiga build does not have (its online menus are SDL-only too: Makefile.amiga
 * SDL_ONLY_SRCS). Guarded here, in United's own file, so no shared file changes. */
#ifdef SWOS_SDL_BUILD

#include "united_api.h"
#include "project_identity.h"
#include "mjson.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define UNITED_API_BASE "https://sensiblesoccer.de/index.php?option=com_swosapi"

static int32_t s_newSite;

void United_SetSite(const char *name)
{
    const char *env = getenv("SWOS_UNITED_SITE");
    if (env && env[0])
        name = env;
    s_newSite = name && strcmp(name, "swosunited") == 0;
}

int32_t United_NewSite(void) { return s_newSite; }

void United_NewApiUrlTo(char *url, uint32_t cap, const char *path, const char *query)
{
    snprintf(url, cap, PROJECT_ACCOUNT_API "%s%s%s", path, query ? "?" : "", query ? query : "");
}

const char *United_NewApiUrl(const char *path, const char *query)
{
    static char url[512];
    United_NewApiUrlTo(url, sizeof url, path, query);
    return url;
}


/* ---- JSON ---- */

static int32_t skip_ws(const char *p, int32_t n, int32_t i)
{
    while (i < n && (p[i] == ' ' || p[i] == '\t' || p[i] == '\r' || p[i] == '\n'))
        i++;
    return i;
}

/* Past the value that starts at i: a string, a nested array/object, or a scalar. */
static int32_t skip_value(const char *p, int32_t n, int32_t i)
{
    int32_t depth = 0;
    if (i >= n)
        return n;
    if (p[i] != '"' && p[i] != '[' && p[i] != '{') {
        while (i < n && p[i] != ',' && p[i] != ']' && p[i] != '}')
            i++;
        while (i > 0 && (p[i - 1] == ' ' || p[i - 1] == '\r' || p[i - 1] == '\n' || p[i - 1] == '\t'))
            i--;
        return i;
    }
    do {
        if (p[i] == '"') {
            for (i++; i < n && p[i] != '"'; i++)
                if (p[i] == '\\')
                    i++;
        } else if (p[i] == '[' || p[i] == '{') {
            depth++;
        } else if (p[i] == ']' || p[i] == '}') {
            depth--;
        }
        i++;
    } while (i < n && depth > 0);
    return i;
}

int32_t United_JsonFind(UnitedJson in, const char *path, UnitedJson *out)
{
    const char *tp;
    int tl;
    if (!in.p || in.n <= 0 || mjson_find(in.p, in.n, path, &tp, &tl) == MJSON_TOK_INVALID)
        return 0;
    out->p = tp;
    out->n = tl;
    return 1;
}

int32_t United_JsonNext(UnitedJson in, int32_t *pos, UnitedJson *key, UnitedJson *val)
{
    const char *p = in.p;
    const int32_t n = in.n;
    int32_t i = *pos, object;
    if (!p || n < 2 || (p[0] != '[' && p[0] != '{'))
        return 0;
    object = p[0] == '{';
    i = skip_ws(p, n, i == 0 ? 1 : i);
    if (i < n && p[i] == ',')
        i = skip_ws(p, n, i + 1);
    if (i >= n || p[i] == ']' || p[i] == '}')
        return 0;
    if (object) {
        int32_t k = skip_value(p, n, i);
        if (key) {
            key->p = p + i + 1;
            key->n = k - i - 2;
        }
        i = skip_ws(p, n, k);
        if (i >= n || p[i] != ':')
            return 0;
        i = skip_ws(p, n, i + 1);
    }
    val->p = p + i;
    i = skip_value(p, n, i);
    val->n = (int32_t)(p + i - val->p);
    *pos = i;
    return 1;
}

static int32_t hex4(const char *s)
{
    int32_t i, v = 0;
    for (i = 0; i < 4; i++) {
        const char c = s[i];
        v = v * 16 + (c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 :
                      c >= 'A' && c <= 'F' ? c - 'A' + 10 : 0);
    }
    return v;
}

/* A JSON string's text (tp/tl with its quotes) into out[cap], cut to fit. mjson_get_string gives
 * the whole string up for "\/" (PHP writes every '/' so), any \u past 00FF and a string longer
 * than the buffer, so it is decoded here: À-ÿ as the letter without its accent (the
 * menu font has plain letters only), anything else past ASCII as '?'. */
static void json_string(const char *tp, int32_t tl, char *out, uint32_t cap)
{
    static const char kLatin1[] = "AAAAAAACEEEEIIIIDNOOOOOxOUUUUYTsaaaaaaaceeeeiiiidnooooo/ouuuuyty";
    const char *s = tp + 1, *end = tp + tl - 1;
    uint32_t n = 0;
    while (s < end && n + 1 < cap) {
        int32_t c = (uint8_t)*s++;
        if (c == '\\' && s < end) {
            const char e = *s++;
            if (e == 'u' && end - s >= 4) {
                c = hex4(s);
                s += 4;
            } else {
                c = e == 'n' || e == 'r' || e == 't' || e == 'b' || e == 'f' ? ' ' : e;
            }
            if (c >= 0xC0 && c <= 0xFF)
                c = kLatin1[c - 0xC0];
            else if (c >= 0x80)
                c = '?';
        } else if (c >= 0x80) {                     /* (raw UTF-8: one '?' a character) */
            if (c >= 0xC0)
                c = '?';
            else
                continue;
        }
        out[n++] = (char)c;
    }
    out[n] = 0;
}

void United_JsonText(UnitedJson in, const char *path, char *out, uint32_t cap)
{
    const char *tp;
    int tl, tok;
    out[0] = 0;
    if (!in.p || in.n <= 0 || cap == 0)
        return;
    tok = mjson_find(in.p, in.n, path, &tp, &tl);
    if (tok == MJSON_TOK_STRING) {
        json_string(tp, tl, out, cap);
    } else if (tok == MJSON_TOK_NUMBER || tok == MJSON_TOK_TRUE || tok == MJSON_TOK_FALSE) {
        snprintf(out, cap, "%.*s", tl, tp);
    }
}

int32_t United_JsonInt(UnitedJson in, const char *path)
{
    char v[24];
    United_JsonText(in, path, v, sizeof v);
    return (int32_t)atol(v);
}

int32_t United_JsonOk(const char *body, uint32_t len)
{
    UnitedJson all = { body, (int32_t)len };
    char v[8];
    United_JsonText(all, "$.status", v, sizeof v);
    return strcmp(v, "ok") == 0;
}

void United_ApiUrlTo(char *url, uint32_t cap, const char *view, const char *query)
{
    snprintf(url, cap, UNITED_API_BASE "&view=%s%s%s", view, query ? "&" : "", query ? query : "");
}

const char *United_ApiUrl(const char *view, const char *query)
{
    static char url[512];
    United_ApiUrlTo(url, sizeof url, view, query);
    return url;
}

const char *United_XmlBlock(const char *p, const char *end, const char *tag, const char **blockEnd)
{
    char open[64], close[64];
    const char *a, *b;
    snprintf(open, sizeof open, "<%s>", tag);
    snprintf(close, sizeof close, "</%s>", tag);
    a = p ? strstr(p, open) : NULL;
    if (!a || a >= end)
        return NULL;
    b = strstr(a, close);
    if (!b || b >= end)
        return NULL;
    *blockEnd = b + strlen(close);
    return a + strlen(open);
}

const char *United_XmlText(const char *p, const char *end, const char *tag, char *out, uint32_t cap)
{
    const char *after, *a = United_XmlBlock(p, end, tag, &after), *b;
    uint32_t n = 0;
    out[0] = 0;
    if (!a)
        return NULL;
    b = after - strlen(tag) - 3;            /* (the start of </tag>) */
    while (a < b && n + 1 < cap) {
        static const struct { const char *ent; char c; } k[5] = {
            { "&amp;", '&' }, { "&lt;", '<' }, { "&gt;", '>' }, { "&quot;", '"' }, { "&apos;", '\'' },
        };
        int32_t i, hit = 0;
        if (*a == '&')
            for (i = 0; i < 5; i++)
                if (strncmp(a, k[i].ent, strlen(k[i].ent)) == 0) {
                    out[n++] = k[i].c;
                    a += strlen(k[i].ent);
                    hit = 1;
                    break;
                }
        if (!hit)
            out[n++] = *a++;
    }
    out[n] = 0;
    return after;
}

#if defined(SWOS_SDL_BUILD) && defined(SWOS_HTTPS)
#include <stdlib.h>
#include "https_client.h"

/* SWOS_HTTPS_TEST=<url> [SWOS_HTTPS_TEST_FORM=<a=1&b=2>]: fetch it, print the status and the
 * start of the body, and exit -- the HTTPS client tried on its own, before the game starts
 * (run from bin/, where cacert.pem is). */
__attribute__((constructor)) static void united_https_test(void)
{
    const char *url = getenv("SWOS_HTTPS_TEST");
    HttpsReply r;
    if (!url || !url[0])
        return;
    Https_Request(url, getenv("SWOS_HTTPS_TEST_FORM"), &r);
    printf("[https-test] %s: status %d, %u bytes\n%.400s\n", url, (int)r.status, (unsigned)r.length,
           r.body ? r.body : "");
    Https_Free(&r);
    exit(r.status == 200 ? 0 : 1);
}
#endif


/* ---- the log-in and its session ---- */

#if defined(SWOS_SDL_BUILD) && defined(SWOS_HTTPS)
#include "https_client.h"
#include "mbedtls/sha256.h"
#endif

static char    s_error[64];
static char    s_user[40];
static char    s_password[64];          /* kept for submitting results (this player's own only) */
static int32_t s_userId;
static char    s_apiKey[80];            /* (the new site's, for this session) */
static int32_t s_checking;
static uint32_t s_ticket;               /* (the log-in's request, Https_StartAsync) */
static int32_t s_wrappedLogin;          /* this log-in sends password_wrapped, not the password */
static int32_t s_wrong;                 /* the last refusal: a wrong name or password */
static char    s_shownName[40];         /* the name as the account spells it (the new site's answer) */
static char    s_streamKey[64];         /* the new site's answer to a typed password: only until
                                         * United_PasswordMask has made the mask from it */

int32_t     United_UserId(void)           { return s_userId; }
/* The logged-in player's name; "" until the site has accepted the log-in, and after a refusal or a
 * wrong password (s_user keeps what was typed, for the log lines) -- so nothing is sent or shown as
 * theirs on a log-in that did not happen. */
const char *United_UserName(void)         { return s_userId > 0 ? s_user : ""; }
const char *United_Password(void)         { return s_password; }
const char *United_ApiKey(void)           { return s_apiKey; }
const char *United_LoginError(void)       { return s_error; }

/* field: "password", or "password_wrapped" (the new site only). */
static void login_begin(const char *user, const char *field, const char *value)
{
    s_userId = 0;
    s_error[0] = 0;
    s_apiKey[0] = 0;
    s_wrong = 0;
    s_shownName[0] = 0;
    memset(s_streamKey, 0, sizeof s_streamKey);
    {   /* The name in small letters, always -- sent so, and kept so (United_UserName): capitals
         * are only how a game shows it, and the account's own spelling is United_ShownName. */
        uint32_t i;
        for (i = 0; user[i] && i < sizeof s_user - 1; i++)
            s_user[i] = (char)(user[i] >= 'A' && user[i] <= 'Z' ? user[i] - 'A' + 'a' : user[i]);
        s_user[i] = 0;
    }
#if defined(SWOS_SDL_BUILD) && defined(SWOS_HTTPS)
    {
        /* The password as typed. In the body, never the URL: it stays out of the site's logs. */
        char u[128], p[200], form[400];
        Https_Escape(s_user, u, sizeof u);
        Https_Escape(value, p, sizeof p);
        if (United_NewSite()) {
            snprintf(form, sizeof form, "username=%s&%s=%s", u, field, p);
            s_checking = Https_StartAsync(United_NewApiUrl("auth/key", NULL), form, &s_ticket) == 0;
        } else if (!s_wrappedLogin) {
            snprintf(form, sizeof form, "section=login&format=csv&usr=%s&pwd=%s", u, p);
            s_checking = Https_StartAsync(United_ApiUrl("user", NULL), form, &s_ticket) == 0;
        } else
            s_checking = 0;             /* (the old site has no wrapped log-in) */
        memset(p, 0, sizeof p);
        memset(form, 0, sizeof form);
        if (!s_checking)
            snprintf(s_error, sizeof s_error, "COULD NOT START THE LOGIN");
    }
#else
    (void)field;
    (void)value;
    snprintf(s_error, sizeof s_error, "THIS BUILD CANNOT LOG IN (NO HTTPS)");
#endif
}

void United_LoginBegin(const char *user, const char *password)
{
    s_wrappedLogin = 0;
    snprintf(s_password, sizeof s_password, "%s", password);
    login_begin(user, "password", password);
}

void United_LoginBeginWrapped(const char *user, const char *wrappedHex)
{
    s_wrappedLogin = 1;
    memset(s_password, 0, sizeof s_password);       /* (not known: the new site's results need none) */
    login_begin(user, "password_wrapped", wrappedHex);
}

int32_t United_CanWrap(void)
{
#if defined(SWOS_SDL_BUILD) && defined(SWOS_HTTPS)
    return United_NewSite();
#else
    return 0;
#endif
}

int32_t United_LoginWrong(void) { return s_wrong; }
const char *United_ShownName(void) { return s_userId > 0 ? s_shownName : ""; }

int32_t United_PasswordMask(uint8_t mask[UNITED_PASSWORD_BYTES])
{
#if defined(SWOS_SDL_BUILD) && defined(SWOS_HTTPS)
    static const char kSalt[] = "SWOSU password:";
    char text[sizeof kSalt + sizeof s_streamKey];
    uint8_t hash[32];
    if (!s_streamKey[0])
        return 0;
    snprintf(text, sizeof text, "%s%s", kSalt, s_streamKey);
    memset(s_streamKey, 0, sizeof s_streamKey);
    if (mbedtls_sha256((const unsigned char *)text, strlen(text), hash, 0) != 0) {
        memset(text, 0, sizeof text);
        return 0;
    }
    memcpy(mask, hash, UNITED_PASSWORD_BYTES);
    memset(text, 0, sizeof text);
    memset(hash, 0, sizeof hash);
    return 1;
#else
    (void)mask;
    return 0;
#endif
}

#if defined(SWOS_SDL_BUILD) && defined(SWOS_HTTPS)
/* The new site's answer (frees it): 1 logged in, -1 refused. */
static int32_t poll_new_site(HttpsReply *reply)
{
    UnitedJson all = { reply->body, (int32_t)reply->length };
    char status[32];
    const int32_t id = United_JsonInt(all, "$.user_id");
    United_JsonText(all, "$.status", status, sizeof status);
    if (strcmp(status, "ok") == 0 && id > 0) {
        s_userId = id;
        United_JsonText(all, "$.api_key", s_apiKey, sizeof s_apiKey);
        United_JsonText(all, "$.username", s_shownName, sizeof s_shownName);
        if (!s_wrappedLogin)            /* (a wrapped log-in's answer never has one) */
            United_JsonText(all, "$.streamkey", s_streamKey, sizeof s_streamKey);
        fprintf(stderr, "[account] logged in as %s (swos.swosunited.com)\n", s_user);
        Https_Free(reply);
        return 1;
    }
    s_wrong = strcmp(status, "invalid_credentials") == 0;
    snprintf(s_error, sizeof s_error, "%s",
             strcmp(status, "too_many_attempts") == 0 ? "TOO MANY TRIES - WAIT 5 MINUTES" :
             strcmp(status, "missing_credentials") == 0 ? "TYPE YOUR USERNAME AND PASSWORD" :
                                                          "WRONG USERNAME OR PASSWORD");
    fprintf(stderr, "[account] login refused for %s (%s)\n", s_user, status[0] ? status : "?");
    Https_Free(reply);
    return -1;
}
#endif

/* After a log-in the site accepted, the caller's own reason to refuse it (SWOS United's ban list):
 * the session forgotten -- id, key, password -- and `why` is United_LoginError's. */
void United_LoginRefuse(const char *why)
{
    s_userId = 0;
    s_apiKey[0] = 0;
    memset(s_password, 0, sizeof s_password);
    memset(s_streamKey, 0, sizeof s_streamKey);
    snprintf(s_error, sizeof s_error, "%s", why ? why : "");
}

int32_t United_LoginPoll(void)
{
#if defined(SWOS_SDL_BUILD) && defined(SWOS_HTTPS)
    HttpsReply reply;
    if (!s_checking)
        return s_userId > 0 ? 1 : -1;
    if (!Https_TakeAsync(s_ticket, &reply))
        return 0;
    s_checking = 0;
    if (United_NewSite() && reply.body && (reply.status == 200 || reply.status == 400 ||
                                           reply.status == 401 || reply.status == 429))
        return poll_new_site(&reply);
    if (reply.status != 200 || !reply.body) {
        snprintf(s_error, sizeof s_error, "%s",
                 reply.status == HTTPS_ECERT ? "SENSIBLESOCCER.DE'S CERTIFICATE DID NOT CHECK OUT" :
                 reply.status == HTTPS_ENOCA ? "NO CERTIFICATE LIST (CACERT.PEM)" :
                 reply.status < 0            ? (United_NewSite() ? "CANNOT REACH SWOS.SWOSUNITED.COM" :
                                                                   "CANNOT REACH SENSIBLESOCCER.DE") :
                 United_NewSite()            ? "SWOS.SWOSUNITED.COM DID NOT ANSWER" :
                                               "SENSIBLESOCCER.DE DID NOT ANSWER");
        fprintf(stderr, "[account] login: no answer (%d)\n", (int)reply.status);
        Https_Free(&reply);
        return -1;
    }
    /* "<user id>;<stream key>": a number before the ';' is a good account. */
    {
        const char *semi = strchr(reply.body, ';');
        const int32_t id = semi ? atoi(reply.body) : 0;
        if (id > 0) {
            s_userId = id;
            fprintf(stderr, "[account] logged in as %s\n", s_user);
            Https_Free(&reply);
            return 1;
        }
    }
    s_wrong = 1;
    snprintf(s_error, sizeof s_error, "WRONG USERNAME OR PASSWORD");
    fprintf(stderr, "[account] login refused for %s\n", s_user);
    Https_Free(&reply);
    return -1;
#else
    return -1;
#endif
}

#endif /* SWOS_SDL_BUILD */
