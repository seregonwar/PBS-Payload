// SPDX-License-Identifier: GPL-3.0-or-later
#include "platform/ps5/standby.h"

#include <arpa/inet.h>
#include <ifaddrs.h>
#include <netinet/in.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#include "common/http/server.h"

#ifndef PBS_STANDBY_TICK_US
#define PBS_STANDBY_TICK_US 250000
#endif
#define TICKS_PER_SECOND 4u
/* How long to follow the network after a wake-up. */
#define NETWORK_FOLLOW_TICKS (120u * TICKS_PER_SECOND)

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static pbs_standby_clock sampled;
static unsigned restored_generation;
static int running;
static pthread_t watcher;
static int watcher_valid;
static int (*notify_user)(const char *);
static void (*resumed_hook)(void);
static volatile sig_atomic_t continued;

static void handle_continue(int signal_number) {
  (void)signal_number;
  continued = 1;
}

static uint64_t clock_ms(clockid_t id) {
  struct timespec now;
  clock_gettime(id, &now);
  return (uint64_t)now.tv_sec * 1000u + (uint64_t)(now.tv_nsec / 1000000);
}

unsigned pbs_standby_generation(void) {
  pthread_mutex_lock(&lock);
  if (running) {
    const int signalled = continued;
    if (signalled) continued = 0;
    pbs_standby_observe(&sampled, signalled, clock_ms(CLOCK_MONOTONIC),
                        clock_ms(CLOCK_REALTIME));
  }
  const unsigned generation = sampled.generation;
  pthread_mutex_unlock(&lock);
  return generation;
}

void pbs_standby_capture_restored(unsigned generation) {
  pthread_mutex_lock(&lock);
  restored_generation = generation;
  pthread_mutex_unlock(&lock);
}

#ifndef PBS_STANDBY_LOCAL_IP
#define PBS_STANDBY_LOCAL_IP local_ip
/* First usable IPv4 address. An interface that is still being configured
 * after wake-up reports 0.0.0.0, which does not count. */
static int local_ip(char *out, size_t size) {
  struct ifaddrs *list = NULL;
  int found = 0;
  if (getifaddrs(&list)) return 0;
  for (struct ifaddrs *entry = list; entry && !found; entry = entry->ifa_next) {
    if (!entry->ifa_addr || entry->ifa_addr->sa_family != AF_INET) continue;
    struct sockaddr_in address;
    memcpy(&address, entry->ifa_addr, sizeof address);
    const uint32_t host = ntohl(address.sin_addr.s_addr);
    if (host == INADDR_ANY || (host >> 24) == 127) continue;
    found = inet_ntop(AF_INET, &address.sin_addr, out, (socklen_t)size) != NULL;
  }
  freeifaddrs(list);
  return found;
}
#endif

static int watching(void) {
  pthread_mutex_lock(&lock);
  const int result = running;
  pthread_mutex_unlock(&lock);
  return result;
}

static void *watch(void *unused) {
  (void)unused;
  unsigned handled = pbs_standby_generation();
  unsigned follow = 0, tick = 0;
  int had_ip = 0, announce = 0;
  char ip[INET_ADDRSTRLEN] = "";
  while (watching()) {
    usleep(PBS_STANDBY_TICK_US);
    const unsigned generation = pbs_standby_generation();
    if (generation != handled) {
      handled = generation;
      follow = NETWORK_FOLLOW_TICKS;
      tick = 0;
      announce = 1;
      /* Also right after wake-up the address may be a leftover: the check one
       * second later reopens the listener again. */
      had_ip = 0;
      pbs_h264_server_rebind();
      if (resumed_hook) resumed_hook();
      continue;
    }
    if (follow) {
      --follow;
      if (++tick % TICKS_PER_SECOND == 0) {
        /* A listener created while the interface was down has been seen to
         * stay unreachable (ps5-payload-manager #166): reopen it once the
         * address is back. */
        const int has_ip = PBS_STANDBY_LOCAL_IP(ip, sizeof ip);
        if (has_ip && !had_ip) pbs_h264_server_rebind();
        had_ip = has_ip;
      }
    }
    pthread_mutex_lock(&lock);
    const int restored = restored_generation == handled;
    pthread_mutex_unlock(&lock);
    if (announce && restored && (had_ip || !follow)) {
      announce = 0;
      const int port = pbs_h264_server_port();
      if (port && notify_user) {
        char message[128];
        if (had_ip)
          snprintf(message, sizeof message, "PBS: service restored\nhttp://%s:%d", ip, port);
        else
          snprintf(message, sizeof message, "PBS: service restored on port %d\nNo network address yet", port);
        notify_user(message);
      }
    }
  }
  return NULL;
}

int pbs_standby_start(int (*notify)(const char *), void (*resumed)(void)) {
  if (watcher_valid) return 0;
  notify_user = notify;
  resumed_hook = resumed;
  struct sigaction action;
  memset(&action, 0, sizeof action);
  action.sa_handler = handle_continue;
  action.sa_flags = SA_RESTART;
  sigemptyset(&action.sa_mask);
  sigaction(SIGCONT, &action, NULL);
  pthread_mutex_lock(&lock);
  running = 1;
  pthread_mutex_unlock(&lock);
  const int rc = pthread_create(&watcher, NULL, watch, NULL);
  if (rc) {
    /* pbs_standby_generation() still samples the clocks without it. */
    return rc;
  }
  watcher_valid = 1;
  return 0;
}

void pbs_standby_stop(void) {
  pthread_mutex_lock(&lock);
  running = 0;
  pthread_mutex_unlock(&lock);
  if (watcher_valid) {
    pthread_join(watcher, NULL);
    watcher_valid = 0;
  }
}
