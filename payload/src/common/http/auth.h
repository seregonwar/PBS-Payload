// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <limits.h>

/* Optional token authentication for the HTTP surface.
 *
 * Self-contained on purpose: this header is included by server.c and pulls in
 * nothing from common/config or common/log, so the PS4 link and every
 * tests/http regression keep their existing source list. A platform that wants
 * authentication calls pbs_h264_server_set_auth() before the server starts;
 * a platform that never calls it (PS4 today) behaves exactly as before.
 *
 * Credentials, in the order they are checked:
 *   Authorization: Bearer <token>   programmatic clients
 *   X-PBS-Token: <token>            programmatic clients
 *   Cookie: pbs_auth=<token>        browsers, which cannot set headers on a
 *                                   navigation, an <img src> or a download
 *
 * POST and DELETE additionally require "X-PBS-Request: 1", a header a
 * cross-site page cannot add to a simple form post, so a foreign page holding
 * nothing but the cookie cannot fire a state change.
 *
 * Known limits, by design and documented for the operator:
 *   - There is no TLS. The token crosses the LAN in clear text.
 *   - A cookie is scoped to a host, not to a port, so two payloads on
 *     different ports of the same console share one pbs_auth cookie.
 *   - The cookie carries the token itself. An opaque random session id would
 *     be better but needs an entropy source that is unverified on console;
 *     it is left as a future improvement.
 *   - Comparison is constant time over a fixed length, so neither the value
 *     nor its length leaks through response timing. */

#define PBS_AUTH_COOKIE "pbs_auth"
#define PBS_AUTH_COOKIE_MAX_AGE 86400

static struct {
  pthread_mutex_t lock;
  /* token/configured are written by pbs_h264_server_set_auth() before any
   * client thread exists, so the hot path reads them without the lock. */
  char token[PBS_AUTH_TOKEN_MAX + 1];
  int configured;
  pbs_http_auth_report_fn report;
  unsigned rejected;  /* guarded by lock */
  unsigned reported;  /* guarded by lock */
} auth = {.lock = PTHREAD_MUTEX_INITIALIZER};

void pbs_h264_server_set_auth(const char *token, pbs_http_auth_report_fn report) {
  memset(auth.token, 0, sizeof auth.token);
  auth.configured = 0;
  auth.report = report;
  auth.rejected = 0;
  auth.reported = 0;
  if (!token || !*token) return;              /* unconfigured: every route open */
  size_t length = strlen(token);
  if (length > PBS_AUTH_TOKEN_MAX) return;    /* refuse rather than truncate */
  memcpy(auth.token, token, length);
  auth.configured = 1;
}

unsigned pbs_h264_server_auth_rejected(void) {
  pthread_mutex_lock(&auth.lock);
  unsigned rejected = auth.rejected;
  pthread_mutex_unlock(&auth.lock);
  return rejected;
}

/* Both buffers are zero padded to the same fixed width, so every comparison
 * reads the same bytes whatever the candidate looks like. */
static int auth_equal(const char *stored, const char *candidate) {
  unsigned char diff = 0;
  for (size_t i = 0; i <= PBS_AUTH_TOKEN_MAX; i++)
    diff |= (unsigned char)(stored[i] ^ candidate[i]);
  return !diff;
}

/* `reason` is always a fixed literal: a submitted value never reaches it. */
static void auth_note_rejected(const char *reason) {
  pbs_http_auth_report_fn report = NULL;
  char message[160];
  pthread_mutex_lock(&auth.lock);
  if (auth.rejected < UINT_MAX) auth.rejected++;
  unsigned total = auth.rejected;
  if (auth.reported < PBS_AUTH_REPORT_LIMIT) {
    auth.reported++;
    report = auth.report;
    snprintf(message, sizeof message, "http request rejected: %s (%u so far)", reason, total);
  } else if (auth.reported == PBS_AUTH_REPORT_LIMIT) {
    auth.reported++;                 /* one closing line, then counting only */
    report = auth.report;
    snprintf(message, sizeof message,
             "http rejections no longer reported individually; %u so far", total);
  }
  pthread_mutex_unlock(&auth.lock);
  if (report) report(message);        /* outside the lock: the log takes its own */
}

/* Copy one header value, trimmed, into a zero padded buffer. Returns the
 * number of times the header appeared, 0 when absent, and -1 when a value did
 * not fit (treated as a rejection by the caller). */
static int auth_header(const char *request, const char *name, char *out, size_t size) {
  size_t name_length = strlen(name);
  int seen = 0;
  memset(out, 0, size);
  /* Stop at the blank line: a request body must never be read as a header. */
  const char *headers_end = strstr(request, "\r\n\r\n");
  if (!headers_end) return -1;
  for (const char *line = strstr(request, "\r\n"); line && line < headers_end; line = strstr(line + 2, "\r\n")) {
    const char *start = line + 2;
    if (start >= headers_end) break;
    if (strncasecmp(start, name, name_length)) continue;
    const char *value = start + name_length;
    if (*value != ':') continue;
    value++;
    while (*value == ' ' || *value == '\t') value++;
    const char *end = strstr(value, "\r\n");
    if (!end) return -1;
    if (!seen) {
      if ((size_t)(end - value) >= size) return -1;
      memcpy(out, value, (size_t)(end - value));
    }
    seen++;
  }
  return seen;
}

/* Look for `name=value` inside any Cookie header, matching a whole cookie
 * name so a different cookie ending in the same text is not accepted. */
static int auth_cookie(const char *request, const char *name, char *out, size_t size) {
  size_t name_length = strlen(name);
  memset(out, 0, size);
  const char *headers_end = strstr(request, "\r\n\r\n");
  if (!headers_end) return 0;
  for (const char *line = strstr(request, "\r\n"); line && line < headers_end; line = strstr(line + 2, "\r\n")) {
    const char *start = line + 2;
    if (start >= headers_end) break;
    if (strncasecmp(start, "Cookie:", 7)) continue;
    const char *end = strstr(start, "\r\n");
    if (!end) return 0;
    for (const char *pair = start + 7; pair && pair < end;) {
      while (pair < end && (*pair == ' ' || *pair == '\t' || *pair == ';')) pair++;
      if (pair >= end) break;
      const char *semicolon = memchr(pair, ';', (size_t)(end - pair));
      const char *stop = semicolon ? semicolon : end;
      if ((size_t)(stop - pair) > name_length && !strncmp(pair, name, name_length) &&
          pair[name_length] == '=') {
        const char *value = pair + name_length + 1;
        if ((size_t)(stop - value) >= size) return 0;   /* oversized: no match */
        memcpy(out, value, (size_t)(stop - value));
        return 1;
      }
      pair = semicolon ? semicolon + 1 : end;
    }
  }
  return 0;
}

/* 1 when the request carries a credential that matches. Never reports why. */
static int auth_credential_ok(const char *request) {
  char value[PBS_AUTH_TOKEN_MAX + 1];
  int seen = auth_header(request, "Authorization", value, sizeof value);
  if (seen == 1 && !strncasecmp(value, "Bearer ", 7)) {
    char bearer[PBS_AUTH_TOKEN_MAX + 1];
    const char *token = value + 7;
    while (*token == ' ') token++;
    memset(bearer, 0, sizeof bearer);
    if (strlen(token) <= PBS_AUTH_TOKEN_MAX) {
      memcpy(bearer, token, strlen(token));
      if (auth_equal(auth.token, bearer)) return 1;
    }
  }
  seen = auth_header(request, "X-PBS-Token", value, sizeof value);
  if (seen == 1 && auth_equal(auth.token, value)) return 1;
  if (auth_cookie(request, PBS_AUTH_COOKIE, value, sizeof value) &&
      auth_equal(auth.token, value)) return 1;
  return 0;
}

static int auth_request_marker(const char *request) {
  char value[8];
  return auth_header(request, "X-PBS-Request", value, sizeof value) == 1 && !strcmp(value, "1");
}

static void auth_deny(int fd, int code, const char *phrase, const char *body, int challenge) {
  char header[256];
  int n = snprintf(header, sizeof header,
                   "HTTP/1.1 %d %s\r\nContent-Type: application/json\r\nContent-Length: %zu\r\n"
                   "%sCache-Control: no-store\r\nConnection: close\r\n\r\n",
                   code, phrase, strlen(body),
                   challenge ? "WWW-Authenticate: Bearer realm=\"PBS\"\r\n" : "");
  if (!send_all(fd, header, (size_t)n)) send_all(fd, body, strlen(body));
}

/* The viewer page, the branding image and the unlock endpoint itself stay
 * reachable without a credential: the first two carry no capture data and the
 * third is where a credential is obtained. */
static int auth_open_route(const char *method, const char *path) {
  if (!strcmp(method, "GET") && (!strcmp(path, "/") || !strcmp(path, "/banner.png"))) return 1;
  return !strcmp(method, "POST") && !strcmp(path, "/auth");
}

/* Returns 1 to continue dispatching, 0 when a reply was already sent. */
static int auth_gate(int fd, const char *method, const char *path, const char *request) {
  if (!auth.configured) return 1;        /* no token in pbs.conf: unchanged */
  if (!strcmp(method, "POST") || !strcmp(method, "DELETE")) {
    if (!auth_request_marker(request)) {
      auth_note_rejected("missing X-PBS-Request on a state change");
      auth_deny(fd, 403, "Forbidden", "{\"error\":\"forbidden\"}", 0);
      return 0;
    }
  }
  if (auth_open_route(method, path)) return 1;
  if (auth_credential_ok(request)) return 1;
  auth_note_rejected("no valid credential");
  auth_deny(fd, 401, "Unauthorized", "{\"error\":\"unauthorized\"}", 1);
  return 0;
}

/* POST /auth: the token arrives in the body, never in the path, so it cannot
 * reach the browser history or a proxy log. On success the same token is
 * handed back as a host scoped cookie the browser attaches to navigations,
 * images and downloads. */
static void auth_grant(int fd, char *request, size_t *used, size_t capacity) {
  static const char denied[] = "{\"error\":\"unauthorized\"}";
  char value[32];
  size_t length = 0;
  if (auth_header(request, "Content-Length", value, sizeof value) == 1 && value[0]) {
    for (const char *p = value; *p; p++) {
      if (*p < '0' || *p > '9') { length = (size_t)-1; break; }
      length = length * 10 + (size_t)(*p - '0');
      if (length > PBS_AUTH_TOKEN_MAX) break;
    }
  } else {
    length = (size_t)-1;
  }
  if (length == (size_t)-1 || !length || length > PBS_AUTH_TOKEN_MAX) {
    auth_note_rejected("unusable /auth body length");
    auth_deny(fd, 401, "Unauthorized", denied, 1);
    return;
  }
  char *body = strstr(request, "\r\n\r\n");
  if (!body) {
    auth_note_rejected("incomplete /auth request");
    auth_deny(fd, 401, "Unauthorized", denied, 1);
    return;
  }
  body += 4;
  /* The body may have been split across TCP segments: read the rest. */
  size_t have = *used - (size_t)(body - request);
  while (have < length && *used < capacity - 1) {
    ssize_t got = recv(fd, request + *used, capacity - 1 - *used, 0);
    if (got <= 0) break;
    *used += (size_t)got;
    request[*used] = 0;
    have = *used - (size_t)(body - request);
  }
  if (have < length) {
    auth_note_rejected("truncated /auth body");
    auth_deny(fd, 401, "Unauthorized", denied, 1);
    return;
  }
  char candidate[PBS_AUTH_TOKEN_MAX + 1];
  memset(candidate, 0, sizeof candidate);
  memcpy(candidate, body, length);
  if (!auth_equal(auth.token, candidate)) {
    auth_note_rejected("wrong token at /auth");
    auth_deny(fd, 401, "Unauthorized", denied, 1);
    return;
  }
  /* No Secure attribute: the payload serves plain HTTP and the browser would
   * drop a Secure cookie. HttpOnly keeps scripts away from it, SameSite=Strict
   * keeps other sites from sending it. */
  char header[320];
  static const char granted[] = "{\"authenticated\":true}";
  int n = snprintf(header, sizeof header,
                   "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\nContent-Length: %zu\r\n"
                   "Set-Cookie: " PBS_AUTH_COOKIE "=%s; Path=/; HttpOnly; SameSite=Strict; Max-Age=%d\r\n"
                   "Cache-Control: no-store\r\nConnection: close\r\n\r\n",
                   sizeof granted - 1, auth.token, PBS_AUTH_COOKIE_MAX_AGE);
  if (!send_all(fd, header, (size_t)n)) send_all(fd, granted, sizeof granted - 1);
}
