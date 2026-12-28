#ifndef _XOPEN_SOURCE
#define _XOPEN_SOURCE 700
#endif
#define _POSIX_C_SOURCE 200809L
#include "ai_usage/config.h"
#include "tui.h"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <locale.h>
#include <langinfo.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

typedef struct {
  pthread_mutex_t mutex;
  pthread_cond_t local_wake;
  pthread_cond_t quota_wake;
  bool stop, local_requested, local_busy, quota_requested, quota_force, quota_busy, ready;
  int days;
  int wake_fd[2];
  volatile sig_atomic_t cancel; /* written and read with __atomic builtins */
  ai_usage_report_t result;
} collector_t;

static volatile sig_atomic_t interrupted;
static ai_config_t cfg;
static int collect_mask;
static const char *providers[] = {"all", "claude", "codex", "antigravity"};
static const int provider_bits[] = {0, AI_PROVIDER_CLAUDE, AI_PROVIDER_CODEX, AI_PROVIDER_ANTIGRAVITY};
#define N_PROVIDERS ((int)(sizeof(providers) / sizeof(providers[0])))
static const char *views[] = {"Overview", "Models", "Daily", "Sessions"};

static void on_signal(int signum) {
  (void)signum;
  interrupted = 1;
}

static void poke_ui(const collector_t *c) {
  if (c->wake_fd[1] >= 0) {
    char b = 'x';
    ssize_t r = write(c->wake_fd[1], &b, 1);
    (void)r;
  }
}

static void *local_worker(void *arg) {
  collector_t *c = arg;
  pthread_mutex_lock(&c->mutex);
  while (!c->stop) {
    while (!c->local_requested && !c->stop) pthread_cond_wait(&c->local_wake, &c->mutex);
    if (c->stop) break;
    int days = c->days;
    c->local_requested = false;
    c->local_busy = true;
    pthread_mutex_unlock(&c->mutex);
    ai_usage_report_t result;
    ai_usage_collect_ex(
        &result, days, collect_mask, AI_COLLECT_CACHE_ONLY, 0.0, cfg.claude_dir, cfg.codex_dir, cfg.antigravity_dir
    );
    pthread_mutex_lock(&c->mutex);
    if (c->ready) ai_usage_report_free(&c->result);
    c->result = result;
    c->ready = true;
    c->local_busy = false;
    poke_ui(c);
  }
  pthread_mutex_unlock(&c->mutex);
  return NULL;
}

/* A provider's quota cache was just written: redraw it now, even if another provider is still pending. */
static void quota_updated(void *arg) {
  collector_t *c = arg;
  pthread_mutex_lock(&c->mutex);
  c->local_requested = true;
  pthread_cond_signal(&c->local_wake);
  pthread_mutex_unlock(&c->mutex);
}

static void *quota_worker(void *arg) {
  collector_t *c = arg;
  pthread_mutex_lock(&c->mutex);
  while (!c->stop) {
    while (!c->quota_requested && !c->stop) pthread_cond_wait(&c->quota_wake, &c->mutex);
    if (c->stop) break;
    bool force = c->quota_force;
    c->quota_requested = c->quota_force = false;
    c->quota_busy = true;
    pthread_mutex_unlock(&c->mutex);
    ai_usage_refresh_quotas(collect_mask, cfg.claude_dir, force, &c->cancel, quota_updated, c);
    pthread_mutex_lock(&c->mutex);
    c->quota_busy = false;
    poke_ui(c);
  }
  pthread_mutex_unlock(&c->mutex);
  return NULL;
}

typedef enum { QUOTA_KEEP, QUOTA_IF_EXPIRED, QUOTA_FORCE } quota_mode_t;

static void request_collect(collector_t *c, int days, quota_mode_t quotas) {
  pthread_mutex_lock(&c->mutex);
  c->days = days;
  c->local_requested = true;
  pthread_cond_signal(&c->local_wake);
  if (quotas != QUOTA_KEEP) {
    c->quota_requested = true;
    if (quotas == QUOTA_FORCE) c->quota_force = true;
    pthread_cond_signal(&c->quota_wake);
  }
  pthread_mutex_unlock(&c->mutex);
}

static bool selected(const ai_provider_usage_t *p, int provider) {
  return provider == 0 || strcmp(p->provider, providers[provider]) == 0;
}

static int choose(const ai_usage_report_t *r, int provider, const ai_provider_usage_t **chosen) {
  int count = 0;
  for (int i = 0; i < r->n_providers; ++i)
    if (selected(&r->providers[i], provider)) chosen[count++] = &r->providers[i];
  return count;
}

static void range_name(int days, char *out, size_t cap) {
  if (days) snprintf(out, cap, "%d day%s", days, days == 1 ? "" : "s");
  else snprintf(out, cap, "all time");
}

/* Row 0: tabs, then the refresh state on the right. Narrow screens shorten the unselected tabs to numbers. */
static void render_tabs(int width, int view, const ai_usage_report_t *r, bool busy) {
  int full = 1, shortened = 1;
  for (int i = 0; i < 4; ++i) {
    int n = (int)strlen(views[i]) + 4;
    full += n + 1;
    shortened += (i == view ? n : 3) + 1;
  }
  int x = 1;
  for (int i = 0; i < 4; ++i) {
    char text[16];
    if (full <= width || (i == view && shortened <= width)) snprintf(text, sizeof(text), " %d %s ", i + 1, views[i]);
    else snprintf(text, sizeof(text), " %d ", i + 1);
    style(i == view ? TAB : MUTED, i == view && !color_ui ? A_UNDERLINE : A_NORMAL);
    put_text(0, x, width - x, text);
    x += (int)strlen(text) + 1;
  }
  char state[32] = "Loading...";
  time_t generated = (time_t)r->generated_at;
  struct tm tm;
  if (busy) snprintf(state, sizeof(state), "Refreshing...");
  else if (r->generated_at && localtime_r(&generated, &tm)) strftime(state, sizeof(state), "Updated %H:%M", &tm);
  int col = width - 1 - (int)strlen(state);
  style(MUTED, A_NORMAL);
  if (col >= x) put_text(0, col, width - col, state);
}

/* Row 1: what is shown and its totals. Whole parts are dropped when they do not fit. */
static void render_totals(int width, const ai_usage_report_t *r, int days, int provider) {
  const char *names[] = {"All providers", "Claude", "Codex", "Antigravity"};
  char range[64];
  range_name(r->generated_at ? r->days : days, range, sizeof(range));
  if (r->generated_at && r->days != days) {
    char wanted[32];
    range_name(days, wanted, sizeof(wanted));
    size_t used = strlen(range);
    snprintf(range + used, sizeof(range) - used, " (loading %s)", wanted);
  }
  const ai_provider_usage_t *chosen[N_PROVIDERS];
  int count = choose(r, provider, chosen);
  ai_token_stats_t total = {0};
  long long sessions = 0;
  for (int i = 0; i < count; ++i) {
    ai_token_stats_add(&total, &chosen[i]->totals);
    sessions += chosen[i]->sessions_count;
  }
  char tokens[32], turns[32], session_count[32];
  ai_fmt_tokens(ai_token_stats_total(&total), tokens, sizeof(tokens));
  snprintf(turns, sizeof(turns), "%lld", (long long)total.turns);
  snprintf(session_count, sizeof(session_count), "%lld", sessions);
  const char *parts[][2] = {
      {"", names[provider]},
      {"", range},
      {tokens, " tokens"},
      {turns, total.turns == 1 ? " turn" : " turns"},
      {session_count, sessions == 1 ? " session" : " sessions"},
  };
  int x = 1;
  for (int i = 0; i < (r->generated_at ? 5 : 2); ++i) {
    int number_width = (int)strlen(parts[i][0]), word_width = (int)strlen(parts[i][1]);
    if (x + (i ? 3 : 0) + number_width + word_width > width - 1) break;
    style(MUTED, A_NORMAL);
    if (i) {
      put_text(1, x, 3, unicode_ui ? " · " : " - ");
      x += 3;
    }
    style(HEADING, A_BOLD);
    put_text(1, x, number_width, parts[i][0]);
    x += number_width;
    style(MUTED, A_NORMAL);
    put_text(1, x, word_width, parts[i][1]);
    x += word_width;
  }
}

/* Word-wraps `text` at column `x`; counts one column per UTF-8 character. */
static void wrapped(canvas_t *c, int x, const char *text) {
  int width = c->width - 2 - x;
  while (*text) {
    int bytes = 0, cells = 0, space = 0;
    while (text[bytes] && cells < width) {
      if (text[bytes] == ' ') space = bytes;
      ++bytes;
      while ((text[bytes] & 0xc0) == 0x80) ++bytes;
      ++cells;
    }
    if (text[bytes] && text[bytes] != ' ' && space) bytes = space;
    char part[256];
    snprintf(part, sizeof(part), "%.*s", bytes, text);
    cell(c, c->line++, x, width, part);
    text += bytes;
    while (*text == ' ') ++text;
  }
}

static int render_help(canvas_t *c) {
  const char *rows[][2] = {
      {NULL, "Keys"},
      {"1-4", "Overview, Models, Daily, Sessions"},
      {"Tab, arrows", "next view (Left arrow: previous)"},
      {"p", "next provider"},
      {"d", "next time range: 1 day, 7 days, 30 days, all time"},
      {"r", "refresh quotas and usage"},
      {"j k, PgUp/Dn", "scroll (also Up, Down, Home, End)"},
      {"? or Esc", "close this help"},
      {"q", "quit"},
      {NULL, ""},
      {NULL, "Reading a card"},
      {"bar", "share of the limit used"},
      {unicode_ui ? "│ on the bar" : "| on the bar",
       "time passed in the window. Bar past the mark: you use it faster than the window refills."},
      {"~36% at reset", "where you end up at the current pace"},
      {"runs out in 48m", "the limit is reached before the reset"},
      {"read 2d ago", "the last known value; Codex only reports quota while it is used"},
      {NULL, ""},
      {NULL, "AI Usage v" AI_USAGE_VERSION},
  };
  bool narrow = c->width < 44; /* no room for two columns: description under its key */
  for (size_t i = 0; i < sizeof(rows) / sizeof(rows[0]); ++i) {
    const char *key = rows[i][0];
    if (!key) {
      style(HEADING, A_BOLD);
      if (*rows[i][1]) wrapped(c, 2, rows[i][1]);
      else ++c->line;
      continue;
    }
    style(HEADING, A_NORMAL);
    cell(c, c->line, 2, narrow ? c->width - 4 : 16, key);
    if (narrow) ++c->line;
    style(MUTED, A_NORMAL);
    wrapped(c, narrow ? 4 : 19, rows[i][1]);
  }
  return c->line;
}

/* Last row: keys on the left, scroll position (or the version) on the right. */
static void render_footer(int row, int width, int offset, int visible, int count) {
  char right[64] = "";
  int right_width = 0;
  bool scrolls = count > visible;
  if (scrolls) {
    bool above = offset > 0, below = offset + visible < count;
    snprintf(
        right,
        sizeof(right),
        "%d-%d of %d%s%s",
        offset + 1,
        below ? offset + visible : count,
        count,
        !above ? "" : unicode_ui ? " ↑" : " ^",
        !below ? "" : unicode_ui ? " ↓" : " v"
    );
    right_width = (int)strlen(right) - (unicode_ui ? 2 * (above + below) : 0);
  }
  const char *keys = "1-4 view  p provider  d days  r refresh  ? help  q quit";
  if (1 + (int)strlen(keys) + (scrolls ? 2 + right_width : 0) + 1 > width) keys = "? help  q quit";
  if (!scrolls) {
    snprintf(right, sizeof(right), "AI Usage v%s", AI_USAGE_VERSION);
    right_width = (int)strlen(right);
  }
  style(MUTED, A_DIM);
  put_text(row, 1, width - 2, keys);
  int col = width - 1 - right_width;
  if (col >= 1 + (int)strlen(keys) + 2) put_text(row, col, right_width, right);
}

static int render_body(canvas_t *c, const ai_usage_report_t *r, int view, int provider) {
  style(MUTED, A_NORMAL);
  if (!r->generated_at) {
    line(c, "Loading usage...");
    return c->line;
  }
  const ai_provider_usage_t *chosen[N_PROVIDERS];
  int count = choose(r, provider, chosen);
  if (view == VIEW_OVERVIEW) render_overview(c, chosen, count);
  else render_table(c, chosen, count, view);
  return c->line;
}

static bool number(const char *text, int minimum, int *out) {
  char *end;
  errno = 0;
  long value = strtol(text, &end, 10);
  if (errno || !*text || *end || value < minimum || value > INT_MAX) return false;
  *out = (int)value;
  return true;
}

static void usage(FILE *out) {
  fprintf(
      out,
      "Usage: ai-usage-tui [--days N | --all] [--provider all|claude|codex|antigravity] [--config PATH]\n"
      "                    [--refresh SECONDS] [--help]\n"
      "Defaults: 7 days, all providers, refresh every 60 seconds (0 disables).\n"
      "Keys: 1-4/Tab/Left/Right views, j/k/Up/Down scroll, PgUp/PgDn/Home/End,\n"
      "      p provider, d days (1/7/30/all), r refresh, ? help (Esc closes), q quit.\n"
  );
}

int main(int argc, char **argv) {
  int days = -1, provider = 0, refresh_seconds = 60;
  const char *config_path = NULL;
  for (int i = 1; i < argc; ++i) {
    const char *arg = argv[i];
    if (!strcmp(arg, "--help") || !strcmp(arg, "-h")) {
      usage(stdout);
      return 0;
    }
    if (!strcmp(arg, "--all")) {
      days = 0;
      continue;
    }
    if (!strcmp(arg, "--config") && i + 1 < argc) {
      config_path = argv[++i];
      continue;
    }
    if ((!strcmp(arg, "--days") || !strcmp(arg, "--refresh") || !strcmp(arg, "--provider")) && i + 1 < argc) {
      const char *value = argv[++i];
      if (!strcmp(arg, "--provider")) {
        int found = -1;
        for (int p = 0; p < N_PROVIDERS; ++p)
          if (!strcmp(value, providers[p])) found = p;
        if (found >= 0) {
          provider = found;
          continue;
        }
      } else if (number(
                     value, !strcmp(arg, "--days") ? 1 : 0, !strcmp(arg, "--days") ? &days : &refresh_seconds
                 ))
        continue;
      fprintf(stderr, "Invalid value for %s: %s\n", arg, value);
    } else fprintf(stderr, "Unknown option or missing value: %s\n", arg);
    usage(stderr);
    return 2;
  }
  char cerr[1100];
  if (ai_config_load(config_path, &cfg, cerr, sizeof(cerr))) {
    fprintf(stderr, "%s\n", cerr);
    return 1;
  }
  if (days < 0) days = cfg.days;
  collect_mask = cfg.mask | provider_bits[provider];
  if (!isatty(STDIN_FILENO) || !isatty(STDOUT_FILENO)) {
    fprintf(
        stderr,
        "ai-usage-tui requires an interactive terminal. Use ai-usage or ai-usage --json for redirected "
        "output.\n"
    );
    return 1;
  }
  if (!getenv("TERM") || !strcmp(getenv("TERM"), "dumb")) {
    fprintf(stderr, "ai-usage-tui requires a supported TERM setting.\n");
    return 1;
  }
  setlocale(LC_ALL, "");
  unicode_ui = !strcmp(nl_langinfo(CODESET), "UTF-8") || !strcmp(nl_langinfo(CODESET), "UTF8");
  collector_t collector = {
      .mutex = PTHREAD_MUTEX_INITIALIZER,
      .local_wake = PTHREAD_COND_INITIALIZER,
      .quota_wake = PTHREAD_COND_INITIALIZER,
      .wake_fd = {-1, -1},
  };
  if (pipe(collector.wake_fd) == 0) {
    for (int i = 0; i < 2; ++i) {
      int fl = fcntl(collector.wake_fd[i], F_GETFL, 0);
      if (fl >= 0) fcntl(collector.wake_fd[i], F_SETFL, fl | O_NONBLOCK);
      fcntl(collector.wake_fd[i], F_SETFD, FD_CLOEXEC);
    }
  }
  pthread_t local_thread, quota_thread;
  int error = pthread_create(&local_thread, NULL, local_worker, &collector);
  if (error) {
    fprintf(stderr, "Cannot start local collector: %s\n", strerror(error));
    if (collector.wake_fd[0] >= 0) close(collector.wake_fd[0]);
    if (collector.wake_fd[1] >= 0) close(collector.wake_fd[1]);
    return 1;
  }
  error = pthread_create(&quota_thread, NULL, quota_worker, &collector);
  if (error) {
    fprintf(stderr, "Cannot start quota refresher: %s\n", strerror(error));
    pthread_mutex_lock(&collector.mutex);
    collector.stop = true;
    pthread_cond_signal(&collector.local_wake);
    pthread_mutex_unlock(&collector.mutex);
    pthread_join(local_thread, NULL);
    if (collector.wake_fd[0] >= 0) close(collector.wake_fd[0]);
    if (collector.wake_fd[1] >= 0) close(collector.wake_fd[1]);
    return 1;
  }
  struct sigaction action = {0}, old_int, old_term;
  action.sa_handler = on_signal;
  sigemptyset(&action.sa_mask);
  sigaction(SIGINT, &action, &old_int);
  sigaction(SIGTERM, &action, &old_term);
  if (!initscr()) {
    fprintf(stderr, "Cannot initialize terminal.\n");
    __atomic_store_n(&collector.cancel, 1, __ATOMIC_RELAXED);
    pthread_mutex_lock(&collector.mutex);
    collector.stop = true;
    pthread_cond_signal(&collector.local_wake);
    pthread_cond_signal(&collector.quota_wake);
    pthread_mutex_unlock(&collector.mutex);
    pthread_join(local_thread, NULL);
    pthread_join(quota_thread, NULL);
    if (collector.wake_fd[0] >= 0) close(collector.wake_fd[0]);
    if (collector.wake_fd[1] >= 0) close(collector.wake_fd[1]);
    return 1;
  }
  color_ui = has_colors();
  if (color_ui) init_theme();
  cbreak();
  noecho();
  keypad(stdscr, TRUE);
  curs_set(0);
  set_escdelay(25);
  timeout(0);
  ai_usage_report_t report = {0};
  int view = 0, offset = 0, help_offset = 0;
  bool quit = false, help = false;
  time_t last_request = time(NULL);
  request_collect(&collector, days, QUOTA_IF_EXPIRED);
  while (!quit && !interrupted) {
    pthread_mutex_lock(&collector.mutex);
    if (collector.ready) {
      ai_usage_report_free(&report);
      report = collector.result;
      memset(&collector.result, 0, sizeof(collector.result));
      collector.ready = false;
    }
    bool busy = collector.local_busy || collector.local_requested || collector.quota_busy || collector.quota_requested;
    pthread_mutex_unlock(&collector.mutex);
    time_t now = time(NULL);
    if (!busy && refresh_seconds && difftime(now, last_request) >= refresh_seconds) {
      request_collect(&collector, days, QUOTA_IF_EXPIRED);
      last_request = now;
      busy = true;
    }
    int height, width;
    getmaxyx(stdscr, height, width);
    erase();
    if (height < 7 || width < 20) {
      safe_print(0, width, "Resize terminal (20x7 min)");
    } else {
      canvas_t canvas = {.offset = help ? help_offset : offset, .height = height - BODY_TOP - 1, .width = width};
      int count = help ? render_help(&canvas) : render_body(&canvas, &report, view, provider);
      int max_offset = count > canvas.height ? count - canvas.height : 0;
      if (canvas.offset > max_offset) {
        *(help ? &help_offset : &offset) = max_offset;
        continue;
      }
      render_tabs(width, view, &report, busy);
      render_totals(width, &report, days, provider);
      render_footer(height - 1, width, canvas.offset, canvas.height, count);
      style(MUTED, A_NORMAL);
    }
    refresh();
    struct pollfd pfds[2] = {
        {.fd = STDIN_FILENO, .events = POLLIN},
        {.fd = collector.wake_fd[0], .events = POLLIN},
    };
    nfds_t npfds = collector.wake_fd[0] >= 0 ? 2 : 1;
    int pr = poll(pfds, npfds, 100);
    if (npfds == 2 && (pfds[1].revents & POLLIN)) {
      char drain[64];
      while (read(collector.wake_fd[0], drain, sizeof(drain)) > 0) {}
    }
    /* The terminal is gone: poll() would return at once forever. */
    if (pr > 0 && (pfds[0].revents & (POLLHUP | POLLERR | POLLNVAL))) break;
    int key = ERR;
    if (pr > 0 && (pfds[0].revents & POLLIN)) {
      timeout(25);
      key = getch();
      timeout(0);
    } else if (!interrupted) {
      key = getch();
    }
    int page = height > BODY_TOP + 1 ? height - BODY_TOP - 1 : 1;
    int *scroll = help ? &help_offset : &offset;
    if (key == 'q') quit = true;
    else if (key == '?') {
      help = !help;
      help_offset = 0;
    } else if (key == 27) help = false;
    else if (key >= '1' && key <= '4') {
      view = key - '1';
      offset = 0;
      help = false;
    } else if (key == '\t' || key == KEY_RIGHT || key == KEY_LEFT) {
      view = (view + (key == KEY_LEFT ? 3 : 1)) % 4;
      offset = 0;
      help = false;
    } else if (key == 'p') {
      do provider = (provider + 1) % N_PROVIDERS;
      while (provider && !(collect_mask & provider_bits[provider]));
      offset = 0;
    } else if (key == 'd') {
      days = days == 1 ? 7 : days == 7 ? 30 : days == 30 ? 0 : 1;
      offset = 0;
      request_collect(&collector, days, QUOTA_KEEP);
    } else if (key == 'r') {
      request_collect(&collector, days, QUOTA_FORCE);
      last_request = now;
    } else if (key == 'j' || key == KEY_DOWN) {
      if (*scroll < INT_MAX) ++*scroll;
    } else if (key == 'k' || key == KEY_UP) {
      if (*scroll) --*scroll;
    } else if (key == KEY_NPAGE) {
      if (*scroll < INT_MAX - page) *scroll += page;
    } else if (key == KEY_PPAGE) *scroll = *scroll > page ? *scroll - page : 0;
    else if (key == KEY_HOME) *scroll = 0;
    else if (key == KEY_END) *scroll = INT_MAX;
  }
  if (color_ui) restore_theme();
  endwin();
  __atomic_store_n(&collector.cancel, 1, __ATOMIC_RELAXED);
  pthread_mutex_lock(&collector.mutex);
  collector.stop = true;
  pthread_cond_signal(&collector.local_wake);
  pthread_cond_signal(&collector.quota_wake);
  pthread_mutex_unlock(&collector.mutex);
  pthread_join(local_thread, NULL);
  pthread_join(quota_thread, NULL);
  if (collector.wake_fd[0] >= 0) close(collector.wake_fd[0]);
  if (collector.wake_fd[1] >= 0) close(collector.wake_fd[1]);
  if (collector.ready) ai_usage_report_free(&collector.result);
  ai_usage_report_free(&report);
  pthread_cond_destroy(&collector.local_wake);
  pthread_cond_destroy(&collector.quota_wake);
  pthread_mutex_destroy(&collector.mutex);
  sigaction(SIGINT, &old_int, NULL);
  sigaction(SIGTERM, &old_term, NULL);
  return 0;
}
