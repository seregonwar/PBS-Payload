// SPDX-License-Identifier: GPL-3.0-or-later
/* Run the real PS5 main(), HTTP server and standby watcher against a fake
 * SceRemotePlay, then put the "console" to sleep in different ways. No device,
 * no ptrace. Each scenario is a child process: main.c keeps static state. */
#define PBS_DATA_DIR "/tmp/pbs-standby-test"
#define PBS_PS5_CONTROLLER 0
#define PBS_STANDBY_COALESCE_MS 300u
#include <unistd.h>
/* Compress the waits: 1 s of payload delay takes 20 ms here. */
static int fast_usleep(unsigned microseconds) {
  return usleep(microseconds / 50u + 1u);
}
/* Console-only syscalls such as thr_set_name must not reach the host kernel. */
#include <sys/syscall.h>
#ifndef SYS_thr_set_name
#define SYS_thr_set_name 0
#endif
#define syscall(...) ((void)0)
static int fake_ip(char *out, size_t size);
#define PBS_STANDBY_LOCAL_IP fake_ip
#define usleep fast_usleep
#define main pbs_main
#include "platform/ps5/main.c"
#undef main
#undef syscall
#include "platform/ps5/standby.c"
#undef usleep
#include <arpa/inet.h>
#include <assert.h>
#include <stdatomic.h>
#include <sys/wait.h>

#define PORT 18190
enum {
  FN_START = 1, FN_STOP, FN_READ, FN_CLOSE, FN_MALLOC, FN_FREE, FN_KEY, FN_HEADERS,
  FN_INIT, FN_OPEN, FN_TERM, FN_SET, FN_CHANGE, FN_CLEAR, FN_MODE, FN_OTHER
};
static const struct { const char *name; int fn; } exports[] = {
    {"sceAvcap2Start", FN_START}, {"sceAvcap2Stop", FN_STOP},
    {"sceAvcap2ReadVideo", FN_READ}, {"sceAvcap2Close", FN_CLOSE},
    {"malloc", FN_MALLOC}, {"free", FN_FREE},
    {"sceAvcap2RequestKeyFrame", FN_KEY},
    {"sceAvcap2GetNonVclNalUnitStream", FN_HEADERS},
    {"sceAvcap2Initialize", FN_INIT}, {"sceAvcap2OpenVideo", FN_OPEN},
    {"sceAvcap2Terminate", FN_TERM},
    {"sceResourceArbitratorSetCallback", FN_SET},
    {"sceResourceArbitratorChangeState", FN_CHANGE},
    {"sceResourceArbitratorClearCallback", FN_CLEAR},
    {"sceAvcap2GetVideoOutMode", FN_MODE}, {"getpid", FN_OTHER}};

/* The fake process. Written by the scenario thread, read by the payload. */
static atomic_int gone, link_dead, quarantined, handles_lost, video_mode = 0x138;
static atomic_int reject_open, frames, opens, abandons, attaches, callback_set, bad_open;
static atomic_uint open_handle, next_handle = 0x100;
static atomic_int have_ip = 1, restored_messages;
static unsigned char memory[0x1000];
static char last_message[3075];
static pthread_mutex_t message_lock = PTHREAD_MUTEX_INITIALIZER;

static int fake_ip(char *out, size_t size) {
  if (have_ip) snprintf(out, size, "192.0.2.7");
  return have_ip;
}
int sceKernelSendNotificationRequest(int a, notify_request_t *request, size_t size, int b) {
  (void)a; (void)size; (void)b;
  pthread_mutex_lock(&message_lock);
  snprintf(last_message, sizeof last_message, "%s", request->message);
  if (strstr(request->message, "service restored")) {
    assert(strstr(request->message, "http://192.0.2.7:18190"));
    ++restored_messages;
  }
  pthread_mutex_unlock(&message_lock);
  return 0;
}
uint32_t kernel_get_fw_version(void) { return 0x13000040u; }
int kernel_dynlib_handle(pid_t pid, const char *name, uint32_t *handle) {
  (void)pid; (void)name; (void)handle;
  return -1;
}
intptr_t kernel_dynlib_mapbase_addr(pid_t pid, uint32_t handle) {
  (void)pid; (void)handle;
  return 0;
}
pid_t pbs_find_pid(const char *name) { (void)name; return 47; }
intptr_t pbs_resolve_in(pid_t pid, const char *module, const char *symbol) {
  (void)pid; (void)module;
  for (unsigned i = 0; i < sizeof exports / sizeof exports[0]; ++i)
    if (!strcmp(exports[i].name, symbol)) return exports[i].fn;
  return 0; /* No OpenAudio: the scenarios are about video. */
}
int pbs_inject_begin(const char *name, pbs_inject_t *ctx) {
  assert(!strcmp(name, "SceRemotePlay"));
  ++attaches;
  if (gone) { if (gone > 0) --gone; errno = ESRCH; return -1; }
  memset(ctx, 0, sizeof *ctx);
  ctx->pid = 47;
  ctx->attached = 1;
  return 0;
}
void pbs_inject_end(pbs_inject_t *ctx) { ctx->attached = 0; }
int pbs_inject_read_at(pbs_inject_t *ctx, intptr_t address, void *out, size_t size) {
  (void)ctx;
  if (link_dead) return -1;
  memcpy(out, (void *)address, size);
  return 0;
}
int pbs_inject_write_at(pbs_inject_t *ctx, intptr_t address, const void *in, size_t size) {
  (void)ctx;
  if (link_dead) return -1;
  memcpy((void *)address, in, size);
  return 0;
}
int pbs_inject_read(pbs_inject_t *ctx, void *out, size_t size) {
  return pbs_inject_read_at(ctx, ctx->scratch, out, size);
}
int pbs_inject_write(pbs_inject_t *ctx, const void *in, size_t size) {
  return pbs_inject_write_at(ctx, ctx->scratch, in, size);
}
static int stale(uint64_t handle) { return handles_lost || handle != open_handle; }
long pbs_inject_call_fast(pbs_inject_t *ctx, intptr_t fn, const uint64_t args[6]) {
  (void)ctx;
  static const long error = 0x80950001L;
  if (link_dead) return PBS_CALL_TIMEOUT;
  switch (fn) {
    case FN_MALLOC: return (long)(intptr_t)malloc(args[0]);
    case FN_FREE: free((void *)(uintptr_t)args[0]); return 0;
    case FN_SET:
      if (callback_set) return 0x819b0007L;
      callback_set = 1;
      return 0;
    case FN_CLEAR: callback_set = 0; return 0;
    case FN_MODE: {
      uint32_t mode = (uint32_t)video_mode;
      memcpy((void *)(uintptr_t)args[0], &mode, sizeof mode);
      return 0;
    }
    case FN_OPEN: {
      ++opens;
      if (open_handle && !handles_lost) ++bad_open;
      if (!video_mode) ++bad_open;
      if (reject_open) return 0x81950008L;
      handles_lost = 0;
      open_handle = ++next_handle;
      uint64_t handle = open_handle;
      memcpy((void *)(uintptr_t)args[0], &handle, sizeof handle);
      return 0;
    }
    case FN_CLOSE:
      if (stale(args[0])) return error;
      open_handle = 0;
      return 0;
    case FN_START: case FN_STOP: case FN_KEY: return stale(args[0]) ? error : 0;
    case FN_HEADERS: {
      if (stale(args[0])) return error;
      unsigned char *out = (unsigned char *)(uintptr_t)args[1];
      const uint64_t sps = 4, pps = 2;
      memset(out, 0, 0x1a8);
      memcpy(out + 0x10, &sps, 8);
      memcpy(out + 0x18, (unsigned char[]){0x67, 0x64, 0, 0x33}, 4);
      memcpy(out + 0x98, &pps, 8);
      memcpy(out + 0xa0, (unsigned char[]){0x68, 0xee}, 2);
      return 0;
    }
    case FN_READ:
      usleep(2000);
      if (stale(args[0])) return error;
      memcpy((void *)(uintptr_t)args[1], (unsigned char[]){0, 0, 0, 1, 0x65, 0x88, 0x80}, 7);
      ++frames;
      return 7;
  }
  return 0;
}
long pbs_inject_call(pbs_inject_t *ctx, intptr_t fn, const uint64_t args[6]) {
  return pbs_inject_call_fast(ctx, fn, args);
}
long pbs_inject_call_fast_fp(pbs_inject_t *ctx, intptr_t fn, const uint64_t args[6], float value) {
  (void)value;
  return pbs_inject_call_fast(ctx, fn, args);
}
int pbs_ps5_worker_boot(pbs_inject_t *ctx, FILE *log) {
  (void)log;
  if (quarantined) return -1;
  link_dead = 0;
  ctx->attached = 0;
  ctx->worker = 1;
  ctx->scratch = (intptr_t)memory;
  ctx->scratch_len = sizeof memory;
  return 0;
}
int pbs_ps5_worker_shutdown(FILE *log) {
  (void)log;
  if (link_dead) quarantined = 1;
  return quarantined ? -1 : 0;
}
void pbs_ps5_worker_abandon(FILE *log) {
  (void)log;
  if (quarantined) { quarantined = 0; ++abandons; }
}
int pbs_ps5_find_native_request(pid_t pid, const pbs_ps5_offset_profile *profile, uint32_t width,
    uint32_t height, uint32_t feature, uint32_t usage, uint32_t resolution, uint32_t fps_mode,
    unsigned char *request, size_t capacity, FILE *report) {
  (void)pid; (void)profile; (void)width; (void)height; (void)feature; (void)usage;
  (void)resolution; (void)fps_mode; (void)request; (void)capacity; (void)report;
  return -1;
}
int pbs_ps5_native_request_has_descriptors(const unsigned char *request, size_t length,
                                           const pbs_ps5_offset_profile *profile) {
  (void)request; (void)length; (void)profile;
  return 0;
}
void pbs_ps5_dump_native_request_diff(FILE *report, const unsigned char *built,
    const unsigned char *native, size_t length, const pbs_ps5_offset_profile *profile) {
  (void)report; (void)built; (void)native; (void)length; (void)profile;
}
void pbs_ps5_dump_export_offsets(FILE *report, pid_t pid) { (void)report; (void)pid; }
void pbs_ps5_dump_dependencies(FILE *report, pbs_inject_t *ctx) { (void)report; (void)ctx; }
void pbs_ps5_dump_initial_user(FILE *report, pbs_inject_t *ctx) { (void)report; (void)ctx; }
void pbs_ps5_dump_request(FILE *report, const char *phase, const unsigned char *request,
                          size_t length) {
  (void)report; (void)phase; (void)request; (void)length;
}
void pbs_ps5_dump_request_changes(FILE *report, const unsigned char *before,
                                  const unsigned char *after, size_t length) {
  (void)report; (void)before; (void)after; (void)length;
}
void pbs_ps5_dump_module_files(FILE *report, pid_t pid, const char *root) {
  (void)report; (void)pid; (void)root;
}

static int wait_until(int (*condition)(int), int value, int timeout_ms) {
  for (int waited = 0; waited < timeout_ms; waited += 5) {
    if (condition(value)) return 1;
    usleep(5000);
  }
  return condition(value);
}
static int frames_reached(int value) { return frames >= value; }
static int opens_reached(int value) { return opens >= value; }
static int restored(int value) { return restored_messages >= value; }

static int http(const char *request) {
  int fd = socket(AF_INET, SOCK_STREAM, 0);
  struct sockaddr_in address = {.sin_family = AF_INET, .sin_port = htons(PORT),
                                .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
  struct timeval timeout = {2, 0};
  setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof timeout);
  char reply[64] = "";
  int ok = !connect(fd, (struct sockaddr *)&address, sizeof address) &&
           send(fd, request, strlen(request), 0) > 0 &&
           recv(fd, reply, sizeof reply - 1, 0) > 0 && strstr(reply, "200 OK");
  close(fd);
  return ok;
}
static int status_ok(int unused) { (void)unused; return http("GET /status.json HTTP/1.1\r\n\r\n"); }

static const char *scenario;
static int is(const char *name) { return !strcmp(scenario, name); }
static void wake(void) { kill(getpid(), SIGCONT); }

static void *drive(void *unused) {
  (void)unused;
  assert(wait_until(frames_reached, 20, 5000));
  assert(wait_until(status_ok, 0, 2000));
  assert(opens == 1 && !restored_messages);
  int cycles = 1, expect_exit = 0;

  if (is("link-dead")) {
    /* SceRemotePlay was replaced: its worker, handles and callback are gone. */
    link_dead = 1; open_handle = 0; callback_set = 0; gone = 2; wake();
  } else if (is("handles-lost")) {
    /* The worker answers, but every pre-sleep handle is refused. */
    handles_lost = 1; have_ip = 0; wake();
    assert(wait_until(opens_reached, 2, 5000));
    usleep(200000);
    assert(!restored_messages); /* not announced before the address is back */
    have_ip = 1;
  } else if (is("before-sleep")) {
    /* The capture breaks while the console is still going down. */
    link_dead = 1; handles_lost = 1;
    usleep(300000);
    assert(opens == 1); /* held, not reopened while awake */
    assert(status_ok(0));
    wake();
  } else if (is("display-late")) {
    handles_lost = 1; video_mode = 0; wake();
    usleep(250000);
    assert(opens == 1); /* no OpenVideo without the output */
    video_mode = 0x138;
  } else if (is("open-rejected")) {
    handles_lost = 1; open_handle = 0; reject_open = 1; wake();
    assert(wait_until(opens_reached, 3, 5000));
    reject_open = 0;
  } else if (is("twice")) {
    cycles = 2;
    link_dead = 1; handles_lost = 1; wake();
  } else if (is("no-wake")) {
    /* A failure on an awake console keeps the old rule: never reopen. */
    link_dead = 1; expect_exit = 1;
  } else if (is("never-back")) {
    link_dead = 1; gone = -1; expect_exit = 1; wake();
  } else if (is("stop-while-waiting")) {
    link_dead = 1; gone = -1; wake();
    usleep(100000);
    assert(wait_until(status_ok, 0, 2000));
    assert(http("POST /stop HTTP/1.1\r\n\r\n"));
    return NULL;
  } else assert(!"unknown scenario");

  if (expect_exit) return NULL;
  for (int cycle = 1; cycle <= cycles; ++cycle) {
    const int before = frames;
    assert(wait_until(restored, cycle, 10000));
    assert(wait_until(frames_reached, before + 20, 5000));
    assert(wait_until(status_ok, 0, 2000));
    assert(!bad_open);
    if (cycle < cycles) {
      usleep(400000); /* past the coalescing window */
      link_dead = 1; handles_lost = 1; wake();
    }
  }
  usleep(200000);
  assert(restored_messages == cycles); /* one message per wake-up */
  assert(http("POST /stop HTTP/1.1\r\n\r\n"));
  return NULL;
}

static int child(const char *name) {
  scenario = name;
  alarm(60);
  pthread_t driver;
  assert(!pthread_create(&driver, NULL, drive, NULL));
  char port[8];
  snprintf(port, sizeof port, "%d", PORT);
  char *arguments[] = {"pbs", "avserve", port, NULL};
  int status = pbs_main(3, arguments);
  pthread_join(driver, NULL);
  assert(status == 0 && strstr(last_message, "PBS: streaming stopped"));
  assert(!pbs_h264_server_running());
  if (is("no-wake")) assert(opens == 1 && attaches == 1);
  if (is("never-back")) assert(opens == 1 && attaches == 9); /* 8 bounded retries */
  if (is("link-dead") || is("before-sleep")) assert(abandons == 1);
  if (is("handles-lost")) assert(!abandons);
  return 0;
}

int main(int argc, char **argv) {
  static const char *const scenarios[] = {
      "link-dead", "handles-lost", "before-sleep", "display-late", "open-rejected",
      "twice", "no-wake", "never-back", "stop-while-waiting"};
  if (argc > 1) return child(argv[1]);
  for (unsigned i = 0; i < sizeof scenarios / sizeof scenarios[0]; ++i) {
    fflush(stdout);
    pid_t pid = fork();
    assert(pid >= 0);
    if (!pid) {
      execv(argv[0], (char *[]){argv[0], (char *)scenarios[i], NULL});
      _exit(127);
    }
    int status = 0;
    assert(waitpid(pid, &status, 0) == pid);
    if (!WIFEXITED(status) || WEXITSTATUS(status)) {
      fprintf(stderr, "standby scenario %s failed status=0x%x\n", scenarios[i], status);
      return 1;
    }
  }
  puts("PS5 standby: capture, listener and notification recover after rest mode; "
       "awake failures still never reopen");
  return 0;
}
