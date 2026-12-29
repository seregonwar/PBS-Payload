// SPDX-License-Identifier: GPL-3.0-or-later
/* Wake-up detection and retry policy; the full flow is in standby_recovery.c. */
#include "platform/ps5/standby.h"
#include <assert.h>
#include <stdio.h>

int main(void) {
  const uint64_t wall = UINT64_C(1800000000000), hour = 3600000;
  pbs_standby_clock clock = {0};
  /* The first sample only primes the clocks. */
  assert(!pbs_standby_observe(&clock, 0, 1000, wall));
  assert(!pbs_standby_observe(&clock, 0, 1250, wall + 250));
  /* A slow tick and small clock corrections are not wake-ups. */
  assert(!pbs_standby_observe(&clock, 0, 6250, wall + 5250));
  assert(!pbs_standby_observe(&clock, 0, 6500, wall + 2000));
  assert(!pbs_standby_observe(&clock, 0, 6750, wall + 6750));
  /* The wall clock set back is not a wake-up either. */
  assert(!pbs_standby_observe(&clock, 0, 7000, wall - hour) && !clock.generation);

  /* SIGCONT alone; the clock hole seen just after belongs to the same one. */
  assert(pbs_standby_observe(&clock, 1, 7250, wall) && clock.generation == 1);
  assert(!pbs_standby_observe(&clock, 0, 7500, wall + hour) && clock.generation == 1);
  /* Monotonic clock stopped during rest mode: only the wall clock jumps. */
  assert(pbs_standby_observe(&clock, 0, 17500, wall + 3 * hour) && clock.generation == 2);
  assert(!pbs_standby_observe(&clock, 1, 17750, wall + 3 * hour + 250));
  /* Monotonic clock running during rest mode: both jump together. */
  assert(pbs_standby_observe(&clock, 0, 17750 + hour, wall + 4 * hour + 250) &&
         clock.generation == 3);

  unsigned total = 0, attempts = 0;
  for (unsigned delay; (delay = pbs_standby_retry_delay(attempts)); ++attempts) total += delay;
  assert(attempts == 8 && attempts > PBS_STANDBY_SETTLE_ATTEMPTS && total < 90000);
  assert(!pbs_standby_retry_delay(1000));
  puts("PS5 standby: wake-up detection, coalescing and bounded retries verified");
  return 0;
}
