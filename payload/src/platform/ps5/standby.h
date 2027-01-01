// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
/* Rest mode recovery.
 *
 * The payload process survives rest mode, but what it was using does not: the
 * capture session, the worker link into SceRemotePlay and the HTTP sockets may
 * all be dead on wake-up. This module notices the wake-up, reopens the HTTP
 * listener and tells the user when the service is back. The capture thread
 * (main.c) polls pbs_standby_generation() and rebuilds the capture itself. */
#include <stdint.h>

/* A wake-up is SIGCONT, or a hole in the clocks longer than this while the
 * watcher samples them four times a second. */
#define PBS_STANDBY_GAP_MS 10000u
/* SIGCONT and the clock hole of one wake-up can be seen at different times. */
#ifndef PBS_STANDBY_COALESCE_MS
#define PBS_STANDBY_COALESCE_MS 10000u
#endif
/* A capture that fails without a wake-up is not reopened, but the payload
 * waits this long before giving up: the console tears the capture down some
 * seconds before it freezes the processes. Counted in awake time. */
#define PBS_STANDBY_HOLD_MS 45000u
/* Attempts during which the display may still be coming up. */
#define PBS_STANDBY_SETTLE_ATTEMPTS 4u

typedef struct {
  int primed, resumed_once;
  uint64_t mono_ms, wall_ms, last_resume_ms;
  unsigned generation;
} pbs_standby_clock;

/* Feed one sample; returns 1 when it reveals a new wake-up. `continued` is
 * non-zero when SIGCONT arrived since the previous sample. Whether the
 * monotonic clock runs during rest mode is not known for every firmware, so
 * both a monotonic hole and a wall clock that ran ahead of it count. */
static inline int pbs_standby_observe(pbs_standby_clock *clock, int continued,
                                      uint64_t mono_ms, uint64_t wall_ms) {
  int resumed = continued;
  if (clock->primed) {
    const int64_t mono = (int64_t)(mono_ms - clock->mono_ms);
    const int64_t wall = (int64_t)(wall_ms - clock->wall_ms);
    if (mono > (int64_t)PBS_STANDBY_GAP_MS ||
        wall - mono > (int64_t)PBS_STANDBY_GAP_MS) resumed = 1;
  }
  clock->primed = 1;
  clock->mono_ms = mono_ms;
  clock->wall_ms = wall_ms;
  if (!resumed || (clock->resumed_once &&
                   mono_ms - clock->last_resume_ms < PBS_STANDBY_COALESCE_MS))
    return 0;
  clock->resumed_once = 1;
  clock->last_resume_ms = mono_ms;
  clock->generation++;
  return 1;
}

/* Delay before capture attempt `attempt` (0-based) after a wake-up; 0 means
 * give up. The first delay lets SceRemotePlay and the display come back. */
static inline unsigned pbs_standby_retry_delay(unsigned attempt) {
  static const unsigned delays[] = {3000, 3000, 5000, 8000, 10000, 15000, 15000, 15000};
  return attempt < sizeof delays / sizeof delays[0] ? delays[attempt] : 0;
}

/* Start watching. `notify` shows a message on the console; `resumed` (may be
 * NULL) runs on the watcher thread after each wake-up. */
int pbs_standby_start(int (*notify)(const char *), void (*resumed)(void));
void pbs_standby_stop(void);
/* Number of wake-ups so far. Samples the clocks itself, so a caller that just
 * saw a remote call fail does not race the watcher. */
unsigned pbs_standby_generation(void);
/* Capture is publishing frames again after the wake-up `generation`. */
void pbs_standby_capture_restored(unsigned generation);
