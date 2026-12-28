#ifndef _XOPEN_SOURCE
#define _XOPEN_SOURCE 700
#endif
#define _POSIX_C_SOURCE 200809L
#include "tui.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <wchar.h>
#include <wctype.h>

/* Right-aligned column; left out whole if it does not fit, since a cut number reads as another one. */
static void num(canvas_t *c, int row, int x, int width, const char *text) {
  char out[32];
  snprintf(out, sizeof(out), "%*s", width, text);
  if (x + width <= c->width) cell(c, row, x, width, out);
}

/* Full token columns need 135; `reserved` is the room taken by everything but the key. */
static int key_width(const canvas_t *c, int reserved) {
  int width = c->width - (c->width >= 135 ? 94 : reserved);
  return width > 40 ? 40 : width < 10 ? 10 : width;
}

/* Returns the row and, in *end, the column where an extra column can start. */
static int stats_row(
    canvas_t *c, const char *provider, const char *key, const ai_token_stats_t *s, int kw, int *end
) {
  int row = c->line++;
  bool total = !strcmp(provider, "TOTAL");
  style(total ? HEADING : provider_color(provider), total ? A_BOLD : A_NORMAL);
  cell(c, row, 2, 12, provider);
  style(total ? HEADING : MUTED, total ? A_BOLD : A_NORMAL);
  cell(c, row, 15, kw, key);
  int x = 16 + kw;
  char value[32];
  snprintf(value, sizeof(value), "%lld", (long long)s->turns);
  num(c, row, x, 7, value);
  x += 9;
  int64_t compact[] = {ai_token_stats_total(s), s->input_tokens, s->output_tokens + s->reasoning_tokens};
  int64_t full[] = {
      s->input_tokens,
      s->cache_read_tokens,
      s->cache_write_tokens,
      s->output_tokens,
      s->reasoning_tokens,
      ai_token_stats_total(s)
  };
  int count = c->width >= 135 ? 6 : 3;
  for (int i = 0; i < count; ++i) {
    ai_fmt_tokens(c->width >= 135 ? full[i] : compact[i], value, sizeof(value));
    style(total || i == (count == 3 ? 0 : 5) ? HEADING : MUTED, total ? A_BOLD : A_NORMAL);
    num(c, row, x, 9, value);
    x += 10;
  }
  style(MUTED, A_NORMAL);
  *end = x;
  return row;
}

static int stats_head(canvas_t *c, const char *key, int kw, int *end) {
  static const char *const compact[] = {"Total", "Input", "Out+Reas"};
  static const char *const full[] = {"Input", "CacheRead", "CacheWr", "Output", "Reasoning", "Total"};
  int row = c->line++, x = 16 + kw;
  style(HEADING, A_BOLD);
  cell(c, row, 2, 12, "Provider");
  cell(c, row, 15, kw, key);
  num(c, row, x, 7, "Turns");
  x += 9;
  for (int i = 0; i < (c->width >= 135 ? 6 : 3); ++i, x += 10)
    num(c, row, x, 9, c->width >= 135 ? full[i] : compact[i]);
  *end = x;
  return row;
}

void stats_line(canvas_t *c, const char *provider, const char *key, const ai_token_stats_t *s) {
  int end;
  stats_row(c, provider, key, s, key_width(c, 56), &end);
}

void stats_header(canvas_t *c, const char *key) {
  int end;
  stats_head(c, key, key_width(c, 56), &end);
  style(MUTED, A_NORMAL);
}

/* One listed model, day or session; order is the provider's place in the chosen list. */
typedef struct {
  const char *provider;
  int order;
  const void *item;
} row_t;

static int tie(const row_t *a, const row_t *b) {
  if (a->order != b->order) return a->order - b->order;
  return (a->item > b->item) - (a->item < b->item);
}

static int by_total(const void *x, const void *y) {
  const row_t *a = x, *b = y;
  int64_t m = ai_token_stats_total(&((const ai_keyed_stats_t *)a->item)->stats);
  int64_t n = ai_token_stats_total(&((const ai_keyed_stats_t *)b->item)->stats);
  return m != n ? (m < n) - (m > n) : tie(a, b);
}

static int by_date(const void *x, const void *y) {
  const row_t *a = x, *b = y;
  int order = strcmp(((const ai_keyed_stats_t *)b->item)->key, ((const ai_keyed_stats_t *)a->item)->key);
  return order ? order : tie(a, b);
}

static int by_updated(const void *x, const void *y) {
  const row_t *a = x, *b = y;
  double m = ((const ai_session_info_t *)a->item)->updated_epoch;
  double n = ((const ai_session_info_t *)b->item)->updated_epoch;
  return m != n ? (m < n) - (m > n) : tie(a, b);
}

/* "2026-12-28 Mon"; a key that is not a real date is shown as it is. */
static void day_label(const char *key, char *out, size_t cap) {
  static const char *const names[] = {"Sun", "Mon", "Tue", "Wed", "Thu", "Fri", "Sat"};
  int y, m, d;
  if (strlen(key) == 10 && sscanf(key, "%4d-%2d-%2d", &y, &m, &d) == 3) {
    struct tm tm = {.tm_year = y - 1900, .tm_mon = m - 1, .tm_mday = d, .tm_hour = 12, .tm_isdst = -1};
    if (mktime(&tm) != (time_t)-1 && tm.tm_mon == m - 1 && tm.tm_mday == d) {
      snprintf(out, cap, "%s %s", key, names[tm.tm_wday]);
      return;
    }
  }
  snprintf(out, cap, "%s", key);
}

/* "today 13:30", "yest. 21:39" or "26 Dec 17:53", in local time. */
static void when_label(double updated, char *out, size_t cap) {
  static const char *const months[] = {"Jan", "Feb", "Mar", "Apr", "May", "Jun",
                                       "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"};
  time_t epoch = (time_t)updated, now = time(NULL);
  struct tm tm, today, yesterday;
  if (updated <= 0 || !localtime_r(&epoch, &tm) || !localtime_r(&now, &today)) {
    snprintf(out, cap, "unknown");
    return;
  }
  /* Calendar day before, from noon: 24 h ago is wrong around a DST change. */
  yesterday = today;
  --yesterday.tm_mday;
  yesterday.tm_hour = 12;
  yesterday.tm_isdst = -1;
  mktime(&yesterday);
  if (tm.tm_year == today.tm_year && tm.tm_yday == today.tm_yday)
    snprintf(out, cap, "today %02d:%02d", tm.tm_hour, tm.tm_min);
  else if (tm.tm_year == yesterday.tm_year && tm.tm_yday == yesterday.tm_yday)
    snprintf(out, cap, "yest. %02d:%02d", tm.tm_hour, tm.tm_min);
  else snprintf(out, cap, "%2d %s %02d:%02d", tm.tm_mday, months[tm.tm_mon], tm.tm_hour, tm.tm_min);
}

/* Bytes and display width of the next character, counted the way put_text draws it. */
static size_t next_char(const char *text, int *width) {
  mbstate_t state = {0};
  wchar_t ch;
  size_t bytes = mbrtowc(&ch, text, MB_CUR_MAX, &state);
  *width = 1;
  if (bytes == (size_t)-1 || bytes == (size_t)-2 || !bytes) return 1;
  if (iswprint(ch) && wcwidth(ch) >= 0) *width = wcwidth(ch);
  return bytes;
}

/* A path that does not fit keeps its end, which names the project. */
static void path_cell(canvas_t *c, int row, int x, int width, const char *path) {
  const char *home = getenv("HOME");
  size_t n = home ? strlen(home) : 0;
  char full[520];
  if (n > 1 && !strncmp(path, home, n) && (path[n] == '/' || !path[n]))
    snprintf(full, sizeof(full), "~%s", path + n);
  else snprintf(full, sizeof(full), "%s", path);
  const char *dots = unicode_ui ? "…" : "...";
  int total = 0, w, room = width - (unicode_ui ? 1 : 3);
  for (const char *p = full; *p; total += w) p += next_char(p, &w);
  if (total <= width || room <= 0) {
    cell(c, row, x, width, full);
    return;
  }
  const char *p = full;
  while (*p && total > room) {
    p += next_char(p, &w);
    total -= w;
  }
  /* Never start inside a UTF-8 character (the C locale steps byte by byte). */
  while ((*p & 0xC0) == 0x80) ++p;
  char out[528];
  snprintf(out, sizeof(out), "%s%s", dots, p);
  cell(c, row, x, width, out);
}

static void session_table(canvas_t *c, const row_t *rows, int n) {
  int model_width = c->width >= 120 ? 24 : c->width >= 90 ? 20 : 18, project = 47 + model_width;
  int row = c->line++;
  style(HEADING, A_BOLD);
  cell(c, row, 2, 12, "Updated");
  cell(c, row, 15, 12, "Provider");
  num(c, row, 28, 9, "Total");
  num(c, row, 38, 7, "Turns");
  cell(c, row, 46, model_width, "Model");
  cell(c, row, project, c->width - project - 1, "Project");
  for (int i = 0; i < n; ++i) {
    row = c->line++;
    if (row < c->offset || row >= c->offset + c->height) continue;
    const ai_session_info_t *s = rows[i].item;
    char text[32];
    when_label(s->updated_epoch, text, sizeof(text));
    style(MUTED, A_NORMAL);
    cell(c, row, 2, 12, text);
    style(provider_color(rows[i].provider), A_NORMAL);
    cell(c, row, 15, 12, rows[i].provider);
    style(HEADING, A_NORMAL);
    ai_fmt_tokens(s->total_tokens, text, sizeof(text));
    num(c, row, 28, 9, text);
    snprintf(text, sizeof(text), "%lld", (long long)s->turns);
    num(c, row, 38, 7, text);
    style(MUTED, A_NORMAL);
    cell(c, row, 46, model_width, s->model);
    if (!s->title[0] && s->cwd[0]) path_cell(c, row, project, c->width - project - 1, s->cwd);
    else cell(c, row, project, c->width - project - 1, s->title[0] ? s->title : s->session_id);
  }
}

static void keyed_table(canvas_t *c, const row_t *rows, int n, int view) {
  bool models = view == VIEW_MODELS;
  int kw = models ? key_width(c, 62) : 14, end;
  int64_t sum = 0, largest = 0;
  ai_token_stats_t total = {0};
  for (int i = 0; i < n; ++i) {
    const ai_keyed_stats_t *k = rows[i].item;
    int64_t tokens = ai_token_stats_total(&k->stats);
    sum += tokens;
    if (tokens > largest) largest = tokens;
    ai_token_stats_add(&total, &k->stats);
  }
  int row = stats_head(c, models ? "Model" : "Date", kw, &end);
  if (models) num(c, row, end, 5, "Share");
  const char *previous = "";
  for (int i = 0; i < n; ++i) {
    const ai_keyed_stats_t *k = rows[i].item;
    int64_t tokens = ai_token_stats_total(&k->stats);
    if (models && !tokens) break; /* sorted last; not listed, but their turns count in TOTAL */
    char label[140] = "";
    if (models) snprintf(label, sizeof(label), "%s", k->key);
    else if (strcmp(previous, k->key)) day_label(k->key, label, sizeof(label));
    previous = k->key;
    row = stats_row(c, rows[i].provider, label, &k->stats, kw, &end);
    if (models) {
      double share = sum ? 100.0 * (double)tokens / (double)sum : 0;
      char text[16];
      if (tokens > 0 && share < 1) snprintf(text, sizeof(text), "<1%%");
      else snprintf(text, sizeof(text), "%.0f%%", share);
      num(c, row, end, 5, text);
    } else if (end + 12 <= c->width && tokens > 0) {
      int cells = (int)(12.0 * (double)tokens / (double)largest + 0.5);
      char bar[12 * 3 + 1] = "";
      for (int j = 0; j < (cells ? cells : 1); ++j) strcat(bar, unicode_ui ? "█" : "#");
      style(provider_color(rows[i].provider), A_NORMAL);
      cell(c, row, end, 12, bar);
    }
  }
  ++c->line;
  stats_row(c, "TOTAL", "", &total, kw, &end);
}

void render_table(canvas_t *c, const ai_provider_usage_t *const *chosen, int count, int view) {
  size_t cap = 0;
  for (int i = 0; i < count; ++i) {
    const ai_provider_usage_t *p = chosen[i];
    cap += (size_t)(view == VIEW_MODELS ? p->n_models : view == VIEW_DAILY ? p->n_days : p->n_sessions);
  }
  row_t *rows = cap ? malloc(cap * sizeof(*rows)) : NULL;
  style(MUTED, A_NORMAL);
  if (cap && !rows) {
    line(c, "Not enough memory to list the usage.");
    return;
  }
  int n = 0;
  for (int i = 0; i < count; ++i) {
    const ai_provider_usage_t *p = chosen[i];
    if (view == VIEW_SESSIONS)
      for (int j = 0; j < p->n_sessions; ++j) rows[n++] = (row_t){p->provider, i, &p->sessions[j]};
    else if (view == VIEW_DAILY)
      for (int j = 0; j < p->n_days; ++j) rows[n++] = (row_t){p->provider, i, &p->by_day[j]};
    else
      for (int j = 0; j < p->n_models; ++j) rows[n++] = (row_t){p->provider, i, &p->by_model[j]};
  }
  if (!n) {
    /* The range is not known here, so the hint also shows for "all time". */
    line(c, "No usage recorded for this provider and time range.");
    line(c, "Press d to change the range.");
  } else {
    qsort(
        rows,
        (size_t)n,
        sizeof(*rows),
        view == VIEW_MODELS  ? by_total
        : view == VIEW_DAILY ? by_date
                             : by_updated
    );
    if (view == VIEW_SESSIONS) session_table(c, rows, n);
    else keyed_table(c, rows, n, view);
  }
  free(rows);
  style(MUTED, A_NORMAL);
}
