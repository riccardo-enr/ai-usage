#define _XOPEN_SOURCE 700
#define _DEFAULT_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pty.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>

static pid_t child = -1;
static int terminal = -1;
static char output[262144];
static size_t used;
static char fixture[256];

static void cleanup(void) {
  if (child > 0) {
    kill(child, SIGKILL);
    waitpid(child, NULL, 0);
  }
  if (terminal >= 0) close(terminal);
  if (!fixture[0]) return;
  char path[512];
  const char *files[] = {
      "/.claude/projects/demo/session.jsonl",
      "/.claude/usage-history.jsonl",
      "/.claude/.credentials.json",
      "/claude-reply.json",
      "/agy.runs",
      "/ai-usage/agy-usage.json",
      "/ai-usage/claude-usage.json",
      "/ai-usage/log-cache.sqlite",
      "/ai-usage/log-cache.sqlite-wal",
      "/ai-usage/log-cache.sqlite-shm",
      "/bin/agy",
      "/agy.pid"
  };
  for (size_t i = 0; i < sizeof(files) / sizeof(files[0]); ++i) {
    snprintf(path, sizeof(path), "%s%s", fixture, files[i]);
    unlink(path);
  }
  const char *dirs[] = {"/.claude/projects/demo", "/.claude/projects", "/.claude", "/ai-usage", "/bin", ""};
  for (size_t i = 0; i < sizeof(dirs) / sizeof(dirs[0]); ++i) {
    snprintf(path, sizeof(path), "%s%s", fixture, dirs[i]);
    rmdir(path);
  }
}

static void require(bool ok, const char *message) {
  if (ok) return;
  fprintf(stderr, "TUI test failed: %s\nCaptured output:\n%.*s\n", message, (int)used, output);
  exit(1);
}

static double monotonic_seconds(void) {
  struct timespec now;
  clock_gettime(CLOCK_MONOTONIC, &now);
  return now.tv_sec + now.tv_nsec / 1e9;
}

static void drain(int milliseconds) {
  struct pollfd descriptor = {.fd = terminal, .events = POLLIN};
  if (poll(&descriptor, 1, milliseconds) <= 0) return;
  ssize_t count;
  while ((count = read(terminal, output + used, sizeof(output) - used - 1)) > 0) {
    used += (size_t)count;
    output[used] = '\0';
    require(used < sizeof(output) - 1, "capture buffer overflow");
  }
}

static void expect_within(const char *text, double start_sec, double max_seconds) {
  double deadline = start_sec + max_seconds;
  while (!strstr(output, text) && monotonic_seconds() < deadline) drain(20);
  if (!strstr(output, text)) {
    double elapsed = monotonic_seconds() - start_sec;
    fprintf(
        stderr,
        "TUI speed/content test failed: '%s' did not appear within %.3fs (elapsed %.3fs)\nCaptured output:\n%.*s\n",
        text,
        max_seconds,
        elapsed,
        (int)used,
        output
    );
    exit(1);
  }
}

static void expect(const char *text) {
  expect_within(text, monotonic_seconds(), 5.0);
}

static void key(const char *text) {
  used = 0;
  output[0] = '\0';
  require(write(terminal, text, strlen(text)) == (ssize_t)strlen(text), "send key");
}

static const char *preload; /* fake curl, for the programs under test only */
static bool ignore_hangup;

static void child_environment(const char *cache_home, const char *extra_bin) {
  setenv("HOME", fixture, 1);
  setenv("XDG_RUNTIME_DIR", fixture, 1);
  setenv("XDG_DATA_HOME", fixture, 1);
  setenv("XDG_CACHE_HOME", cache_home, 1);
  setenv("TERM", "xterm-256color", 1);
  setenv("LC_ALL", "C.UTF-8", 1);
  const char *names[] = {"PATH", "LD_PRELOAD"};
  const char *first[] = {extra_bin, preload};
  for (int i = 0; i < 2; ++i) {
    if (!first[i]) continue;
    const char *rest = getenv(names[i]);
    char value[4096];
    snprintf(value, sizeof(value), "%s%s%s", first[i], rest && *rest ? ":" : "", rest ? rest : "");
    setenv(names[i], value, 1);
  }
}

static void launch_sized(const char *executable, const char *provider, int rows, int cols, const char *extra_bin) {
  struct winsize size = {.ws_row = (unsigned short)rows, .ws_col = (unsigned short)cols};
  used = 0;
  output[0] = '\0';
  child = forkpty(&terminal, NULL, NULL, &size);
  require(child >= 0, "forkpty");
  if (child == 0) {
    child_environment(fixture, extra_bin);
    if (ignore_hangup) signal(SIGHUP, SIG_IGN);
    if (provider) execl(executable, executable, "--provider", provider, "--refresh", "0", (char *)NULL);
    execl(executable, executable, "--refresh", "0", (char *)NULL);
    _exit(127);
  }
  require(fcntl(terminal, F_SETFL, O_NONBLOCK) == 0, "nonblocking PTY");
}

/* Exit code of `ai-usage --refresh-quotas` for one provider, or all if NULL; stderr is discarded. */
static int refresh_quotas(const char *executable, const char *provider, const char *cache_home, const char *extra_bin) {
  pid_t pid = fork();
  require(pid >= 0, "fork CLI");
  if (pid == 0) {
    child_environment(cache_home, extra_bin);
    int null_fd = open("/dev/null", O_WRONLY);
    if (null_fd >= 0) dup2(null_fd, STDERR_FILENO);
    if (provider) execl(executable, executable, "--refresh-quotas", "--provider", provider, (char *)NULL);
    execl(executable, executable, "--refresh-quotas", (char *)NULL);
    _exit(127);
  }
  int status = 0;
  require(waitpid(pid, &status, 0) == pid && WIFEXITED(status), "CLI exits");
  return WEXITSTATUS(status);
}

static void launch(const char *executable, const char *provider) {
  launch_sized(executable, provider, 30, 160, NULL);
}

static double finish_within(int signal_number, double max_seconds) {
  double t0 = monotonic_seconds();
  if (signal_number) require(kill(child, signal_number) == 0, "send signal");
  else key("q");
  double deadline = t0 + max_seconds;
  int status = 0;
  pid_t ended = 0;
  while (monotonic_seconds() < deadline) {
    drain(20);
    ended = waitpid(child, &status, WNOHANG);
    if (ended == child) break;
  }
  double elapsed = monotonic_seconds() - t0;
  if (ended != child) {
    fprintf(stderr, "TUI exit exceeded %.3fs budget (elapsed %.3fs)\n", max_seconds, elapsed);
    exit(1);
  }
  child = -1;
  require(WIFEXITED(status) && WEXITSTATUS(status) == 0, "clean exit");
  struct termios settings;
  require(tcgetattr(terminal, &settings) == 0, "read restored terminal settings");
  require((settings.c_lflag & (ICANON | ECHO)) == (ICANON | ECHO), "restore canonical input and echo");
  close(terminal);
  terminal = -1;
  return elapsed;
}

/* The body fake_curl.c serves in place of the Claude usage API. */
static void claude_reply(double used_pct) {
  char path[512];
  snprintf(path, sizeof(path), "%s/claude-reply.json", fixture);
  FILE *file = fopen(path, "w");
  require(file != NULL, "open Claude reply");
  fprintf(
      file,
      "{\"five_hour\":{\"utilization\":%.1f,\"resets_at\":\"2099-01-01T00:00:00Z\"},"
      "\"seven_day\":{\"utilization\":12.0,\"resets_at\":\"2099-01-01T00:00:00Z\"}}",
      used_pct
  );
  require(fclose(file) == 0, "write Claude reply");
}

static void age_cache(const char *name, int seconds) {
  char path[512];
  snprintf(path, sizeof(path), "%s/ai-usage/%s", fixture, name);
  struct timespec then = {.tv_sec = time(NULL) - seconds};
  struct timespec times[2] = {then, then};
  require(utimensat(AT_FDCWD, path, times, 0) == 0, "set cache age");
}

/* Waits until the stub agy has written its pid. */
static long wait_for_pid(const char *path) {
  double deadline = monotonic_seconds() + 5.0;
  long pid = 0;
  while (pid <= 0 && monotonic_seconds() < deadline) {
    drain(20);
    FILE *file = fopen(path, "r");
    if (!file) continue;
    if (fscanf(file, "%ld", &pid) != 1) pid = 0;
    fclose(file);
  }
  require(pid > 0, "stub agy started");
  return pid;
}

static int agy_runs(void) {
  char path[512];
  snprintf(path, sizeof(path), "%s/agy.runs", fixture);
  struct stat st;
  return stat(path, &st) == 0 ? (int)st.st_size : 0; /* the stub appends one byte per run */
}

static void expect_agy_runs(int count) {
  double deadline = monotonic_seconds() + 5.0;
  while (agy_runs() < count && monotonic_seconds() < deadline) drain(20);
  require(agy_runs() == count, "number of agy runs");
}

static void finish(int signal_number) {
  finish_within(signal_number, 5.0);
}

int main(int argc, char **argv) {
  require(argc == 4, "expected TUI, CLI and fake curl paths");
  atexit(cleanup);
  snprintf(fixture, sizeof(fixture), "/tmp/ai-usage-tui-test-XXXXXX");
  require(mkdtemp(fixture) != NULL, "create fixture");
  char path[512];
  const char *dirs[] = {"/.claude", "/.claude/projects", "/.claude/projects/demo", "/ai-usage"};
  for (size_t i = 0; i < sizeof(dirs) / sizeof(dirs[0]); ++i) {
    snprintf(path, sizeof(path), "%s%s", fixture, dirs[i]);
    require(mkdir(path, 0700) == 0, "create fixture directory");
  }
  time_t now = time(NULL);
  struct tm utc;
  gmtime_r(&now, &utc);
  char timestamp[64];
  strftime(timestamp, sizeof(timestamp), "%Y-%m-%dT%H:%M:%SZ", &utc);
  snprintf(path, sizeof(path), "%s/.claude/projects/demo/session.jsonl", fixture);
  FILE *file = fopen(path, "w");
  require(file != NULL, "open session fixture");
  fprintf(
      file,
      "{\"type\":\"assistant\",\"timestamp\":\"%s\",\"sessionId\":\"tui-session\",\"cwd\":\"tui-test-project/"
      "café\",\"message\":{\"id\":\"tui-message\",\"model\":\"tui-test-model\",\"usage\":{\"input_tokens\":"
      "100,\"output_tokens\":50}}}\n",
      timestamp
  );
  require(fclose(file) == 0, "write session fixture");
  snprintf(path, sizeof(path), "%s/.claude/usage-history.jsonl", fixture);
  file = fopen(path, "w");
  require(file != NULL, "open quota fixture");
  fprintf(
      file,
      "{\"t\":%lld,\"pct\":25,\"reset\":%lld,\"pct7\":40,\"reset7\":%lld}\n",
      (long long)now,
      (long long)now + 9000,
      (long long)now + 300000
  );
  require(fclose(file) == 0, "write quota fixture");
  /* Fresh cached `agy -p /usage` reply, so the TUI never spawns agy. */
  snprintf(path, sizeof(path), "%s/ai-usage/agy-usage.json", fixture);
  file = fopen(path, "w");
  require(file != NULL, "open agy fixture");
  fputs(
      "{\"command\":{\"data\":{\"groups\":[{\"name\":\"Gemini Models\",\"buckets\":["
      "{\"window\":\"5h\",\"remaining_fraction\":0.6,\"reset_time\":\"2099-01-01T00:00:00Z\"}]}]}}}",
      file
  );
  require(fclose(file) == 0, "write agy fixture");

  launch(argv[1], NULL);
  expect("claude");
  expect("25.0%");
  key("2");
  expect("tui-test-model");
  key("3");
  char day[11];
  snprintf(day, sizeof(day), "%.10s", timestamp);
  expect(day);
  key("4");
  expect("tui-test-project");
  expect("café");
  key("1");
  expect("25.0%");
  key("p");
  expect("Claude");
  key("d");
  expect("30");
  key("r");
  key("2");
  expect("tui-test-model");
  key("1");
  expect("25.0%");
  struct winsize narrow = {.ws_row = 8, .ws_col = 24};
  require(ioctl(terminal, TIOCSWINSZ, &narrow) == 0, "resize small");
  drain(100);
  struct winsize normal = {.ws_row = 30, .ws_col = 80};
  used = 0;
  output[0] = '\0';
  require(ioctl(terminal, TIOCSWINSZ, &normal) == 0, "resize normal");
  expect("25.0%");
  key("p");
  expect("odex"); /* only the characters that differ from "Claude" are redrawn */
  key("2");
  expect("No usage");
  key("p");
  expect("Antigravity");
  key("1");
  expect("5h Gemini");
  expect("40.0%");
  key("2");
  key("p");
  expect("tui-test-model");
  expect("150");
  finish(0);

  launch(argv[1], "codex");
  expect("codex");
  key("2");
  expect("No ");
  finish(SIGTERM);

  /* Startup & quit speed requirement: with expired agy cache + 10s sleeping stub agy,
   * first usage + "(cached)" + "Refreshing..." must render in < 500ms, and 'q' must exit in < 500ms. */
  char bindir[300];
  snprintf(bindir, sizeof(bindir), "%s/bin", fixture);
  require(mkdir(bindir, 0700) == 0, "create bin dir");
  snprintf(path, sizeof(path), "%s/agy", bindir);
  file = fopen(path, "w");
  require(file != NULL, "create stub agy");
  fprintf(file, "#!/bin/sh\necho $$ > '%s/agy.pid'\nexec sleep 10\n", fixture);
  require(fclose(file) == 0, "close stub agy");
  require(chmod(path, 0755) == 0, "chmod stub agy");

  snprintf(path, sizeof(path), "%s/ai-usage/agy-usage.json", fixture);
  struct timespec old_times[2] = {
      {.tv_sec = now - 3600, .tv_nsec = 0},
      {.tv_sec = now - 3600, .tv_nsec = 0},
  };
  require(utimensat(AT_FDCWD, path, old_times, 0) == 0, "backdate agy cache");

  double t0 = monotonic_seconds();
  launch_sized(argv[1], NULL, 30, 90, bindir);
  expect_within("25.0%", t0, 0.5);
  expect_within("40.0%", t0, 0.5);
  expect_within("read 1h ago", t0, 0.5);
  expect_within("Refreshing...", t0, 0.5);
  double startup_ms = (monotonic_seconds() - t0) * 1000.0;
  char pid_path[512];
  snprintf(pid_path, sizeof(pid_path), "%s/agy.pid", fixture);
  long agy_pid = wait_for_pid(pid_path);
  double quit_ms = finish_within(0, 0.5) * 1000.0;
  require(kill((pid_t)agy_pid, 0) != 0, "stub agy process must be terminated on quit");

  /* Claude's quota is drawn while agy (the 10 s stub) is still running. */
  snprintf(path, sizeof(path), "%s/.claude/.credentials.json", fixture);
  file = fopen(path, "w");
  require(file != NULL, "open credentials fixture");
  fputs("{\"claudeAiOauth\":{\"accessToken\":\"test-token\"}}", file);
  require(fclose(file) == 0, "write credentials fixture");
  snprintf(path, sizeof(path), "%s/claude-reply.json", fixture);
  require(setenv("FAKE_CLAUDE_REPLY", path, 1) == 0, "set fake Claude reply");
  preload = argv[3];
  claude_reply(61.5);
  t0 = monotonic_seconds();
  launch_sized(argv[1], NULL, 30, 90, bindir);
  expect_within("61.5", t0, 2.0);
  finish_within(0, 0.5);

  /* Caches 4 min old are fresh: opening fetches nothing, while each `r` fetches both providers again. */
  snprintf(path, sizeof(path), "%s/agy", bindir);
  file = fopen(path, "w");
  require(file != NULL, "replace stub agy");
  fprintf(file, "#!/bin/sh\nprintf x >> '%s/agy.runs'\nexec cat '%s/ai-usage/agy-usage.json'\n", fixture, fixture);
  require(fclose(file) == 0, "close stub agy");
  age_cache("agy-usage.json", 240);
  age_cache("claude-usage.json", 240);
  claude_reply(83.2);
  launch_sized(argv[1], NULL, 30, 90, bindir);
  expect("61.5");
  drain(300);
  drain(300);
  require(!strstr(output, "83.2") && agy_runs() == 0, "fresh caches must not be fetched on open");
  key("r");
  expect("83.2");
  expect_agy_runs(1);
  claude_reply(94.7);
  key("r");
  expect("94.7");
  expect_agy_runs(2);
  finish(0);

  /* The timer's command fetches although both caches are fresh. */
  claude_reply(37.5);
  require(refresh_quotas(argv[2], NULL, fixture, bindir) == 0, "--refresh-quotas must fetch fresh caches");
  expect_agy_runs(3);
  snprintf(path, sizeof(path), "%s/ai-usage/claude-usage.json", fixture);
  file = fopen(path, "r");
  require(file != NULL, "open refreshed Claude cache");
  char body[512] = "";
  size_t body_len = fread(body, 1, sizeof(body) - 1, file);
  body[body_len] = '\0';
  fclose(file);
  require(strstr(body, "37.5") != NULL, "--refresh-quotas must store the new Claude reply");

  /* A cache that cannot be written is a failed refresh. */
  char missing_dir[300];
  snprintf(missing_dir, sizeof(missing_dir), "%s/no/dir", fixture);
  require(refresh_quotas(argv[2], "antigravity", missing_dir, bindir) == 1, "unwritable agy cache must exit 1");
  require(refresh_quotas(argv[2], "claude", missing_dir, bindir) == 1, "unwritable Claude cache must exit 1");

  /* agy closes its output but does not exit: quitting must not wait for it. */
  unlink(pid_path);
  snprintf(path, sizeof(path), "%s/agy", bindir);
  file = fopen(path, "w");
  require(file != NULL, "replace stub agy");
  fprintf(
      file,
      "#!/bin/sh\ncat '%s/ai-usage/agy-usage.json'\nexec >&-\necho $$ > '%s'\nexec sleep 10\n",
      fixture,
      pid_path
  );
  require(fclose(file) == 0, "close stub agy");
  age_cache("agy-usage.json", 3600);
  launch_sized(argv[1], NULL, 30, 90, bindir);
  wait_for_pid(pid_path);
  drain(200);
  drain(200);
  finish_within(0, 0.5);

  /* Help opens over any view and closes again. */
  launch_sized(argv[1], NULL, 24, 90, bindir);
  expect("37.5%");
  key("?");
  expect("runs out in 48m");
  key("?");
  expect("37.5%");
  key("?");
  expect("runs out in 48m");
  key("\033");
  expect("37.5%");
  finish(0);

  /* 80% used with half of the window left runs out in 37 min; a week-old session is listed after a new one. */
  snprintf(path, sizeof(path), "%s/ai-usage/claude-usage.json", fixture);
  file = fopen(path, "w");
  require(file != NULL, "open Claude cache");
  time_t reset = time(NULL) + 9000;
  gmtime_r(&reset, &utc);
  strftime(timestamp, sizeof(timestamp), "%Y-%m-%dT%H:%M:%SZ", &utc);
  fprintf(file, "{\"five_hour\":{\"utilization\":80.0,\"resets_at\":\"%s\"}}", timestamp);
  require(fclose(file) == 0, "write Claude cache");
  age_cache("agy-usage.json", 0);
  snprintf(path, sizeof(path), "%s/.claude/projects/demo/session.jsonl", fixture);
  file = fopen(path, "w");
  require(file != NULL, "rewrite sessions");
  for (int i = 0; i < 2; ++i) {
    time_t when = time(NULL) - (i ? 60 : 4 * 86400);
    gmtime_r(&when, &utc);
    strftime(timestamp, sizeof(timestamp), "%Y-%m-%dT%H:%M:%SZ", &utc);
    fprintf(
        file,
        "{\"type\":\"assistant\",\"timestamp\":\"%s\",\"sessionId\":\"s%d\",\"cwd\":\"/work/%s\",\"message\":{"
        "\"id\":\"m%d\",\"model\":\"tui-test-model\",\"usage\":{\"input_tokens\":10,\"output_tokens\":5}}}\n",
        timestamp,
        i,
        i ? "newer-project" : "older-project",
        i
    );
  }
  require(fclose(file) == 0, "write sessions");
  launch_sized(argv[1], NULL, 24, 90, bindir);
  expect("runs out in 37m");
  key("4");
  expect("older-project");
  expect("newer-project");
  require(strstr(output, "newer-project") < strstr(output, "older-project"), "newest session first");
  finish(0);

  /* The terminal disappears and SIGHUP is ignored: the TUI must exit instead of spinning. */
  ignore_hangup = true;
  launch_sized(argv[1], "codex", 30, 90, bindir);
  expect("codex");
  close(terminal);
  terminal = -1;
  double hangup_deadline = monotonic_seconds() + 2.0;
  pid_t hung_up = 0;
  while ((hung_up = waitpid(child, NULL, WNOHANG)) == 0 && monotonic_seconds() < hangup_deadline) usleep(20000);
  require(hung_up == child, "exit when the terminal disappears");
  child = -1;

  printf("TUI pseudo-terminal tests passed (cached startup: %.1fms, quit during agy: %.1fms).\n", startup_ms, quit_ms);
  return 0;
}
