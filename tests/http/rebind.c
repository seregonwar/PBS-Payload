// SPDX-License-Identifier: GPL-3.0-or-later
/* After rest mode the listener is reopened on the same port while the server,
 * and with it the capture session, keeps running. */
#include "common/http/server.h"
#include <arpa/inet.h>
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#define PORT 18191

static int connect_client(void) {
  int fd = socket(AF_INET, SOCK_STREAM, 0);
  assert(fd >= 0);
  struct sockaddr_in address = {.sin_family = AF_INET, .sin_port = htons(PORT),
                                .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
  struct timeval timeout = {3, 0};
  assert(!setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof timeout));
  if (!connect(fd, (struct sockaddr *)&address, sizeof address)) return fd;
  close(fd);
  return -1;
}
static int request(int fd, const char *text) {
  char reply[64] = "";
  return send(fd, text, strlen(text), 0) > 0 && recv(fd, reply, sizeof reply - 1, 0) > 0 &&
         strstr(reply, "200 OK");
}
static int serves(void) {
  int fd = connect_client();
  int ok = fd >= 0 && request(fd, "GET /status.json HTTP/1.1\r\n\r\n");
  if (fd >= 0) close(fd);
  return ok;
}

int main(void) {
  const unsigned char sps[] = {0x67, 0x42, 0, 0x1f}, pps[] = {0x68, 0xce};
  pbs_h264_server_rebind(); /* not running: nothing to do */
  assert(!pbs_h264_server_running());
  assert(!pbs_h264_server_start(PORT, 1280, 720, sps, sizeof sps, pps, sizeof pps));
  assert(serves());
  for (int cycle = 0; cycle < 3; ++cycle) {
    int viewer = connect_client();
    assert(viewer >= 0 && request(viewer, "GET /frames HTTP/1.1\r\n\r\n"));
    pbs_h264_server_rebind();
    /* The old viewer is released instead of holding a slot. */
    char byte;
    while (recv(viewer, &byte, 1, 0) > 0) {}
    close(viewer);
    int back = 0;
    for (int i = 0; i < 200 && !(back = serves()); ++i) usleep(10000);
    assert(back && pbs_h264_server_running() && pbs_h264_server_port() == PORT);
  }
  pbs_h264_server_stop();
  pbs_h264_server_wait();
  assert(!serves());
  puts("HTTP listener reopens on its port and releases old clients");
  return 0;
}
