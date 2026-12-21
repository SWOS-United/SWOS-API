/*
 * united_api.h -- SWOS United's online API, the game's side (client/src/united_api.c, in
 * SWOS-API): the site's address (swos.swosunited.com), its JSON answers, and the log-in and its
 * session. The game's screens call it; they live in SWOS United (its src/).
 */
#ifndef UNITED_API_H
#define UNITED_API_H

#include "swos_types.h"

/* The site's API: PROJECT_ACCOUNT_API "<path>", and "?<query>" after it when given. In a static
 * buffer: copy it before the next call (the To form: any thread). */
const char *United_NewApiUrl(const char *path, const char *query);
void        United_NewApiUrlTo(char *url, uint32_t cap, const char *path, const char *query);

/* Its replies are JSON. A span of it: an object, an array or one value. */
typedef struct { const char *p; int32_t n; } UnitedJson;
/* The value at a JSONPath ("$.users", "$.details.name") in a span; 0 when there is none. */
int32_t     United_JsonFind(UnitedJson in, const char *path, UnitedJson *out);
/* The next member of an array or object, in one pass (*pos starts at 0): its value, and for an
 * object its key (the quotes left out; key may be NULL). 0 at the end. */
int32_t     United_JsonNext(UnitedJson in, int32_t *pos, UnitedJson *key, UnitedJson *val);
/* The value at path as text: a string decoded, a number or true/false as written, null or
 * nothing "". The site sends a number as a number or as text depending on the field. */
void        United_JsonText(UnitedJson in, const char *path, char *out, uint32_t cap);
/* ... and as a number (a number, or text holding one); 0 when it is neither. */
int32_t     United_JsonInt(UnitedJson in, const char *path);
/* "status":"ok" -- what every good reply says. */
int32_t     United_JsonOk(const char *body, uint32_t len);



/* The log-in: Begin with the name and password, then Poll
 * each frame -- 0 still asking, 1 logged in, -1 refused (United_LoginError says why). */
void        United_LoginBegin(const char *user, const char *password);
int32_t     United_LoginPoll(void);
/* The remembered password's log-in: the password XOR the site's mask for it
 * (United_PasswordMask), 22 bytes as 44 hex digits, sent as password_wrapped. The site takes
 * the mask off; its answer has no stream key, so the stored value never gives the password. */
enum { UNITED_PASSWORD_BYTES = 22 };
void        United_LoginBeginWrapped(const char *user, const char *wrappedHex);
/* After a log-in with the typed password the site took: the mask for that password --
 * SHA-256("SWOSU password:" + its stream key), the first 22 bytes -- once (the key is wiped
 * then). 0: none (a wrapped log-in, asked already). */
int32_t     United_PasswordMask(uint8_t mask[UNITED_PASSWORD_BYTES]);
/* 1: the last refusal was a wrong name or password, not a network error or too many tries. */
int32_t     United_LoginWrong(void);
/* The logged-in player's name as the account spells it (the site says it), for showing only --
 * the name is sent in small letters regardless; "" when the site did not say. */
const char *United_ShownName(void);
const char *United_LoginError(void);
void        United_LoginRefuse(const char *why);   /* (a log-in the caller will not have) */
/* The logged-in player (0 / "": nobody). */
int32_t     United_UserId(void);
const char *United_UserName(void);
const char *United_ApiKey(void);        /* the site's key for this session; "" none */
/* What the site's log-in gave for a matchmaker: who this account is, signed by the site, good for a
 * day. Not secret from the matchmaker, which checks it with the site's public key -- but whoever
 * holds it is this account there, so it goes to the matchmaker alone. "" none (not logged in, or a
 * site that signs none). */
const char *United_MatchmakerToken(void);


#endif /* UNITED_API_H */
