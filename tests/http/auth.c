// SPDX-License-Identifier: GPL-3.0-or-later
/* HTTP authentication: what is reachable without a credential, which
 * credentials are accepted, the extra header a state change needs, and the
 * bounded reporting of rejections. Loopback only, no console. */
#include "common/http/server.h"
#include <arpa/inet.h>
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

#define TOKEN "s3cr3t-TOKEN-value"
#define COOKIE "pbs_auth=" TOKEN

static int reports;
static char last_report[256];

static void collect(const char *message) {
  reports++;
  snprintf(last_report, sizeof last_report, "%s", message);
}

static int start(int port) {
  const unsigned char sps[] = {0x67, 0x4d, 0x40, 0x28}, pps[] = {0x68, 0xee};
  assert(!pbs_h264_server_start(port, 1280, 720, sps, sizeof sps, pps, sizeof pps));
  return pbs_h264_server_port();
}

static void stop(void) { pbs_h264_server_stop(); pbs_h264_server_wait(); }

static int connect_to(int port) {
  int fd = socket(AF_INET, SOCK_STREAM, 0);
  assert(fd >= 0);
  struct timeval timeout = {.tv_sec = 3};
  assert(!setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof timeout));
  struct sockaddr_in addr = {.sin_family = AF_INET, .sin_port = htons(port),
                             .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
  assert(!connect(fd, (struct sockaddr *)&addr, sizeof addr));
  return fd;
}

static char response[4096];

static void drain(int fd) {
  memset(response, 0, sizeof response);
  size_t used = 0;
  ssize_t n;
  while (used < sizeof response - 1 &&
         (n = recv(fd, response + used, sizeof response - 1 - used, 0)) > 0)
    used += (size_t)n;
  close(fd);
  assert(used > 0);
}

/* Send one request and return the response text. */
static const char *ask(int port, const char *text) {
  int fd = connect_to(port);
  size_t length = strlen(text);
  assert(send(fd, text, length, 0) == (ssize_t)length);
  drain(fd);
  /* No rejection may ever echo the submitted token. */
  if (strstr(response, " 401 ") || strstr(response, " 403 "))
    assert(!strstr(response, TOKEN));
  return response;
}

/* Same, with the body delivered in a second segment. */
static const char *ask_split(int port, const char *head, const char *body) {
  int fd = connect_to(port);
  assert(send(fd, head, strlen(head), 0) == (ssize_t)strlen(head));
  struct timespec pause = {.tv_nsec = 50 * 1000 * 1000};
  nanosleep(&pause, NULL);
  assert(send(fd, body, strlen(body), 0) == (ssize_t)strlen(body));
  drain(fd);
  return response;
}

static int status_is(const char *text, const char *code) {
  return !strncmp(text, "HTTP/1.1 ", 9) && !strncmp(text + 9, code, 3);
}

/* Without a token in pbs.conf nothing changes: every route stays open and no
 * extra header is required. This pins the chosen "open by default" policy. */
static void verify_unconfigured_is_unchanged(void) {
  pbs_h264_server_set_auth(NULL, collect);
  int port = start(18120);
  assert(status_is(ask(port, "GET /status.json HTTP/1.1\r\nHost: x\r\n\r\n"), "200"));
  assert(status_is(ask(port, "GET /config.json HTTP/1.1\r\nHost: x\r\n\r\n"), "200"));
  /* A state change needs no marker header while authentication is off. */
  assert(status_is(ask(port, "POST /video/keyframe HTTP/1.1\r\nHost: x\r\n\r\n"), "200"));
  assert(status_is(ask(port, "GET /input/status HTTP/1.1\r\nHost: x\r\n\r\n"), "200"));
  stop();
  assert(pbs_h264_server_auth_rejected() == 0 && reports == 0);

  /* An empty token, and one longer than the server stores, both leave it off
   * rather than enabling a half configured gate. */
  char oversized[PBS_AUTH_TOKEN_MAX + 8];
  memset(oversized, 'x', sizeof oversized - 1);
  oversized[sizeof oversized - 1] = '\0';
  pbs_h264_server_set_auth("", collect);
  port = start(18130);
  assert(status_is(ask(port, "GET /status.json HTTP/1.1\r\nHost: x\r\n\r\n"), "200"));
  stop();
  pbs_h264_server_set_auth(oversized, collect);
  port = start(18140);
  assert(status_is(ask(port, "GET /status.json HTTP/1.1\r\nHost: x\r\n\r\n"), "200"));
  stop();
  assert(pbs_h264_server_auth_rejected() == 0);
  puts("auth: without a token every route behaves exactly as before");
}

static void verify_open_and_closed_routes(void) {
  reports = 0;
  pbs_h264_server_set_auth(TOKEN, collect);
  int port = start(18150);

  /* Open: the viewer shell and the branding image carry no capture data, and
   * the banner is an <img src> that cannot send a header. */
  assert(status_is(ask(port, "GET / HTTP/1.1\r\nHost: x\r\n\r\n"), "200"));
  const char *banner = ask(port, "GET /banner.png HTTP/1.1\r\nHost: x\r\n\r\n");
  assert(!status_is(banner, "401") && !status_is(banner, "403"));

  /* Closed: content, control and information. */
  static const char *const closed[] = {
    "GET /status.json HTTP/1.1\r\nHost: x\r\n\r\n",
    "GET /config.json HTTP/1.1\r\nHost: x\r\n\r\n",
    "GET /frames HTTP/1.1\r\nHost: x\r\n\r\n",
    "GET /audio HTTP/1.1\r\nHost: x\r\n\r\n",
    "GET /video.h264 HTTP/1.1\r\nHost: x\r\n\r\n",
    "GET /audio.wav HTTP/1.1\r\nHost: x\r\n\r\n",
    "GET /recordings HTTP/1.1\r\nHost: x\r\n\r\n",
    "GET /recordings/clip.h264 HTTP/1.1\r\nHost: x\r\n\r\n",
    "GET /recording/settings HTTP/1.1\r\nHost: x\r\n\r\n",
    "GET /rtp/video?port=19999 HTTP/1.1\r\nHost: x\r\n\r\n",
    "GET /input/status HTTP/1.1\r\nHost: x\r\n\r\n",
  };
  for (size_t i = 0; i < sizeof closed / sizeof *closed; i++)
    assert(status_is(ask(port, closed[i]), "401"));
  assert(strstr(response, "WWW-Authenticate: Bearer"));
  stop();
  puts("auth: the viewer shell stays open, content and control answer 401");
}

static void verify_accepted_credentials(void) {
  pbs_h264_server_set_auth(TOKEN, collect);
  int port = start(18160);
  static const char *const good[] = {
    "GET /status.json HTTP/1.1\r\nHost: x\r\nAuthorization: Bearer " TOKEN "\r\n\r\n",
    "GET /status.json HTTP/1.1\r\nHost: x\r\nauthorization:   Bearer " TOKEN "\r\n\r\n",
    "GET /status.json HTTP/1.1\r\nHost: x\r\nX-PBS-Token: " TOKEN "\r\n\r\n",
    "GET /status.json HTTP/1.1\r\nHost: x\r\nCookie: " COOKIE "\r\n\r\n",
    "GET /status.json HTTP/1.1\r\nHost: x\r\nCookie: theme=dark; " COOKIE "; a=1\r\n\r\n",
  };
  for (size_t i = 0; i < sizeof good / sizeof *good; i++)
    assert(status_is(ask(port, good[i]), "200"));

  static const char *const bad[] = {
    "GET /status.json HTTP/1.1\r\nHost: x\r\nAuthorization: Bearer wrong-token-value\r\n\r\n",
    "GET /status.json HTTP/1.1\r\nHost: x\r\nAuthorization: Bearer s3cr3t-TOKEN-valu\r\n\r\n",
    "GET /status.json HTTP/1.1\r\nHost: x\r\nAuthorization: Bearer \r\n\r\n",
    "GET /status.json HTTP/1.1\r\nHost: x\r\nAuthorization: Basic " TOKEN "\r\n\r\n",
    "GET /status.json HTTP/1.1\r\nHost: x\r\nX-PBS-Token: \r\n\r\n",
    /* a cookie whose name merely ends in the expected one must not match */
    "GET /status.json HTTP/1.1\r\nHost: x\r\nCookie: xpbs_auth=" TOKEN "\r\n\r\n",
    /* duplicated credential headers are ambiguous and refused */
    "GET /status.json HTTP/1.1\r\nHost: x\r\nAuthorization: Bearer " TOKEN
        "\r\nAuthorization: Bearer wrong\r\n\r\n",
    "GET /status.json HTTP/1.1\r\nHost: x\r\nX-PBS-Token: " TOKEN
        "\r\nX-PBS-Token: wrong\r\n\r\n",
  };
  for (size_t i = 0; i < sizeof bad / sizeof *bad; i++)
    assert(status_is(ask(port, bad[i]), "401"));
  stop();
  puts("auth: bearer, X-PBS-Token and the cookie are accepted; near misses are not");
}

/* A page on another site can hold the cookie but cannot add a custom header,
 * so every state change demands one. */
static void verify_state_changes_need_the_marker(void) {
  pbs_h264_server_set_auth(TOKEN, collect);
  int port = start(18170);

  assert(status_is(ask(port, "POST /video/keyframe HTTP/1.1\r\nHost: x\r\nCookie: " COOKIE "\r\n\r\n"), "403"));
  assert(status_is(ask(port, "POST /capture/restart HTTP/1.1\r\nHost: x\r\nCookie: " COOKIE "\r\n\r\n"), "403"));
  assert(status_is(ask(port, "POST /record/start HTTP/1.1\r\nHost: x\r\nCookie: " COOKIE "\r\n\r\n"), "403"));
  assert(status_is(ask(port, "DELETE /recordings/clip.h264 HTTP/1.1\r\nHost: x\r\nCookie: " COOKIE "\r\n\r\n"), "403"));
  /* the controller routes are covered by the same rule */
  assert(status_is(ask(port, "POST /input/connect HTTP/1.1\r\nHost: x\r\nX-PBS-Input: 1\r\nCookie: " COOKIE "\r\n\r\n"), "403"));

  /* With the marker and a credential the route runs again. */
  assert(status_is(ask(port, "POST /video/keyframe HTTP/1.1\r\nHost: x\r\nX-PBS-Request: 1\r\nCookie: " COOKIE "\r\n\r\n"), "200"));
  /* The marker alone is not a credential. */
  assert(status_is(ask(port, "POST /video/keyframe HTTP/1.1\r\nHost: x\r\nX-PBS-Request: 1\r\n\r\n"), "401"));
  /* A wrong marker value is refused. */
  assert(status_is(ask(port, "POST /video/keyframe HTTP/1.1\r\nHost: x\r\nX-PBS-Request: 0\r\nCookie: " COOKIE "\r\n\r\n"), "403"));
  /* An unauthenticated caller can no longer be handed a controller session. */
  assert(status_is(ask(port, "POST /input/connect HTTP/1.1\r\nHost: x\r\nX-PBS-Input: 1\r\nX-PBS-Request: 1\r\n\r\n"), "401"));
  /* A GET is not a state change and needs no marker. */
  assert(status_is(ask(port, "GET /status.json HTTP/1.1\r\nHost: x\r\nCookie: " COOKIE "\r\n\r\n"), "200"));
  /* A ranged download keeps working for the in-browser preview. */
  const char *ranged = ask(port, "GET /recordings/clip.h264 HTTP/1.1\r\nHost: x\r\nRange: bytes=0-15\r\nCookie: " COOKIE "\r\n\r\n");
  assert(!status_is(ranged, "401") && !status_is(ranged, "403"));
  stop();
  puts("auth: POST and DELETE also require X-PBS-Request, including /input/");
}

static void verify_auth_endpoint(void) {
  pbs_h264_server_set_auth(TOKEN, collect);
  int port = start(18180);

  /* The unlock endpoint is reachable without a credential, but still needs
   * the marker, and the token travels in the body, never in the path. */
  const char *granted = ask(port,
      "POST /auth HTTP/1.1\r\nHost: x\r\nX-PBS-Request: 1\r\nContent-Length: 18\r\n\r\n" TOKEN);
  assert(status_is(granted, "200"));
  assert(strstr(granted, "Set-Cookie: pbs_auth=" TOKEN));
  assert(strstr(granted, "HttpOnly") && strstr(granted, "SameSite=Strict"));
  assert(!strstr(granted, "Secure"));          /* plain HTTP would drop it */
  assert(strstr(granted, "Cache-Control: no-store"));

  const char *refused = ask(port,
      "POST /auth HTTP/1.1\r\nHost: x\r\nX-PBS-Request: 1\r\nContent-Length: 5\r\n\r\nwrong");
  assert(status_is(refused, "401") && !strstr(refused, "Set-Cookie"));

  assert(status_is(ask(port, "POST /auth HTTP/1.1\r\nHost: x\r\nContent-Length: 18\r\n\r\n" TOKEN), "403"));
  assert(status_is(ask(port, "POST /auth HTTP/1.1\r\nHost: x\r\nX-PBS-Request: 1\r\n\r\n"), "401"));
  assert(status_is(ask(port,
      "POST /auth HTTP/1.1\r\nHost: x\r\nX-PBS-Request: 1\r\nContent-Length: 9999\r\n\r\n" TOKEN), "401"));

  /* A body that arrives in a later segment is still read. */
  const char *split = ask_split(port,
      "POST /auth HTTP/1.1\r\nHost: x\r\nX-PBS-Request: 1\r\nContent-Length: 18\r\n\r\n", TOKEN);
  assert(status_is(split, "200") && strstr(split, "Set-Cookie: pbs_auth="));

  /* A header-looking line inside the body must not be read as a header. */
  assert(status_is(ask(port,
      "GET /status.json HTTP/1.1\r\nHost: x\r\nContent-Length: 33\r\n\r\n"
      "X-PBS-Token: " TOKEN "\r\n"), "401"));
  stop();
  puts("auth: POST /auth grants a host scoped cookie and refuses everything else");
}

/* A hostile client must not be able to fill or rotate the operator log. */
static void verify_reporting_is_bounded(void) {
  reports = 0;
  last_report[0] = '\0';
  pbs_h264_server_set_auth(TOKEN, collect);
  int port = start(18190);
  for (int i = 0; i < 40; i++)
    assert(status_is(ask(port, "GET /status.json HTTP/1.1\r\nHost: x\r\n\r\n"), "401"));
  stop();
  assert(pbs_h264_server_auth_rejected() == 40);     /* every rejection counted */
  assert(reports == PBS_AUTH_REPORT_LIMIT + 1);      /* detail, then one closing line */
  assert(strstr(last_report, "no longer reported individually"));
  assert(!strstr(last_report, TOKEN));
  puts("auth: rejections are counted in full but reported only a bounded number of times");
}

int main(void) {
  verify_unconfigured_is_unchanged();
  verify_open_and_closed_routes();
  verify_accepted_credentials();
  verify_state_changes_need_the_marker();
  verify_auth_endpoint();
  verify_reporting_is_bounded();
  pbs_h264_server_set_auth(NULL, NULL);
  puts("HTTP auth tests passed");
  return 0;
}
