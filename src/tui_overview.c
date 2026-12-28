#ifndef _XOPEN_SOURCE
#define _XOPEN_SOURCE 700
#endif
#define _POSIX_C_SOURCE 200809L
#include "tui.h"

#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

static void card_border(canvas_t *c, int row, int x, int width, bool top) {
  const char *left = unicode_ui ? (top ? "╭" : "╰") : "+";
  const char *right = unicode_ui ? (top ? "╮" : "╯") : "+";
  cell(c, row, x, 1, left);
  for (int j = 1; j < width - 1; ++j) cell(c, row, x + j, 1, unicode_ui ? "─" : "-");
  cell(c, row, x + width - 1, 1, right);
}

/* Text at `off` columns into a card, clipped one column short of its right border. */
static void field(canvas_t *c, int row, int x, int width, int off, int max, const char *text) {
  int avail = width - 2 - off;
  if (avail > max) avail = max;
  if (avail > 0) cell(c, row, x + off, avail, text);
}

/* "claude · 1.43B tokens · 62 sessions" in the top border; whole parts are dropped when it is too narrow. */
static void card_title(canvas_t *c, const ai_provider_usage_t *p, int row, int x, int width) {
  const char *dot = unicode_ui ? " · " : " - ";
  char tokens[32], part[2][64];
  ai_fmt_tokens(ai_token_stats_total(&p->totals), tokens, sizeof(tokens));
  snprintf(part[0], sizeof(part[0]), "%s%s tokens", dot, tokens);
  snprintf(part[1], sizeof(part[1]), "%s%d session%s", dot, p->sessions_count, p->sessions_count == 1 ? "" : "s");
  int off = 2, end = width - 2, name = (int)strlen(p->provider);
  style(TRACK, A_NORMAL);
  field(c, row, x, width, 1, 1, " ");
  style(provider_color(p->provider), A_BOLD);
  field(c, row, x, width, off, name, p->provider);
  off += name;
  style(MUTED, A_NORMAL);
  for (int i = 0; i < 2; ++i) {
    int cells = (int)strlen(part[i]) - (unicode_ui ? 1 : 0); /* "·" is two bytes, one column */
    if (off + cells + 1 > end) break;
    cell(c, row, x + off, cells, part[i]);
    off += cells;
  }
  field(c, row, x, width, off, 1, " ");
}

static void quota_bar(
    canvas_t *c, const ai_quota_window_t *q, int row, int x, int width, int accent, double now, bool ended
) {
  const char *blocks[] = {" ", "▏", "▎", "▍", "▌", "▋", "▊", "▉", "█"};
  double fill = !ended && isfinite(q->used_pct) ? fmax(0, fmin(100, q->used_pct)) * width / 100 : 0;
  double elapsed = 0;
  bool has_elapsed = !ended && ai_quota_elapsed_pct(q, now, &elapsed) && isfinite(elapsed);
  int marker = has_elapsed ? (int)(fmax(0, fmin(100, elapsed)) * (width - 1) / 100) : -1;
  for (int j = 0; j < width; ++j) {
    int fraction = (int)lround(fmax(0, fmin(1, fill - j)) * 8);
    style(j == marker ? MUTED : fraction ? (q->used_pct >= 90 ? WARNING : accent) : TRACK, A_NORMAL);
    cell(
        c,
        row,
        x + j,
        1,
        j == marker  ? (unicode_ui ? "│" : "|")
        : unicode_ui ? (fraction ? blocks[fraction] : "─")
                     : (fraction ? "#" : ".")
    );
  }
}

/* The reset and status texts of one quota; returns the status colour. */
static int quota_text(const ai_quota_window_t *q, double now, char reset[64], char status[64]) {
  double age = q->has_updated ? fmax(0, now - q->updated_epoch) : 0;
  char span[32];
  reset[0] = status[0] = '\0';
  if (q->has_reset && q->reset_epoch <= now) {
    snprintf(reset, 64, "window ended");
    if (q->has_updated) {
      fmt_age(age, span, sizeof(span));
      snprintf(status, 64, "read %s", span);
    }
    return MUTED;
  }
  if (!q->has_reset && q->used_pct == 0) {
    snprintf(status, 64, "unused");
    return MUTED;
  }
  if (q->has_reset) {
    ai_fmt_duration(q->reset_epoch - now, span, sizeof(span));
    snprintf(reset, 64, "resets in %s", span);
  } else snprintf(reset, 64, "no reset time");
  if (q->used_pct >= 100) {
    snprintf(status, 64, "limit reached");
    return DANGER;
  }
  double at = q->has_updated ? fmin(q->updated_epoch, now) : now, projected = 0;
  bool has_projection = (!q->from_history || q->has_updated) && ai_quota_projected_pct(q, at, &projected);
  bool recent = q->has_updated ? age <= 3600 : !q->from_history;
  if (has_projection && projected > 100 && recent) {
    /* Pace over the window up to the reading, minus the time since then. */
    double seconds = q->window_seconds - (q->reset_epoch - at);
    double left = (100 - q->used_pct) * seconds / q->used_pct - (now - at);
    if (left <= 0) snprintf(status, 64, "running out");
    else {
      ai_fmt_duration(left, span, sizeof(span));
      snprintf(status, 64, "runs out in %s", span);
    }
    return DANGER;
  }
  if (age > 300) {
    fmt_age(age, span, sizeof(span));
    snprintf(status, 64, "read %s", span);
  } else if (has_projection) snprintf(status, 64, "~%.0f%% at reset", projected);
  return MUTED;
}

/* Draws the rows inside a card from `y` and returns the row after the last one. */
static int card_rows(canvas_t *c, const ai_provider_usage_t *p, int y, int x, int width, double now) {
  int accent = provider_color(p->provider);
  const char *dot = unicode_ui ? " · " : " - ";
  char text[128];
  if (!p->n_quotas) {
    style(MUTED, A_NORMAL);
    snprintf(text, sizeof(text), "No quota reading%s%s", dot, p->quota_note[0] ? p->quota_note : "unavailable");
    field(c, y++, x, width, 2, width, text);
  }
  /* One row per quota when wide, otherwise the reset and status go on a second one. */
  bool wide = width >= 76;
  int label_width = width - 11 < 13 ? width - 11 : 13;
  int pct = label_width + 3, bar = pct + 8;
  for (int i = 0; i < p->n_quotas; ++i) {
    const ai_quota_window_t *q = &p->quotas[i];
    char reset[64], status[64];
    int color = quota_text(q, now, reset, status);
    bool ended = q->has_reset && q->reset_epoch <= now;
    int main_color = ended || (!q->has_reset && q->used_pct == 0) ? MUTED : HEADING;
    style(main_color, A_NORMAL);
    field(c, y, x, width, 2, label_width, q->label);
    if (q->is_token_window) {
      char tokens[32];
      int64_t projected;
      ai_fmt_tokens(q->window_tokens, tokens, sizeof(tokens));
      snprintf(text, sizeof(text), "%s tokens / %lld turns", tokens, (long long)q->window_turns);
      field(c, y++, x, width, pct, width, text);
      status[0] = '\0';
      color = MUTED;
      if (!ended && ai_quota_projected_tokens(q, now, &projected)) {
        ai_fmt_tokens(projected, tokens, sizeof(tokens));
        snprintf(status, sizeof(status), "~%s at reset", tokens);
      }
    } else {
      snprintf(text, sizeof(text), "%5.1f%%", q->used_pct);
      field(c, y, x, width, pct, 6, text);
      /* Wide rows keep 17 + 1 + 18 columns for the reset and status after the bar. */
      int bar_width = width - 2 - bar - (wide ? 38 : 0);
      quota_bar(c, q, y, x + bar, bar_width, accent, now, ended);
      ++y;
      if (wide) {
        style(MUTED, A_NORMAL);
        field(c, y - 1, x, width, width - 38, 17, reset);
        style(color, A_NORMAL);
        field(c, y - 1, x, width, width - 20, 18, status);
        continue;
      }
    }
    int off = 4;
    style(MUTED, A_NORMAL);
    field(c, y, x, width, off, width, reset);
    off += (int)strlen(reset);
    if (reset[0] && status[0]) {
      /* Too long for one row: the status gets its own instead of being cut. */
      if (off + 3 + (int)strlen(status) > width - 2) {
        ++y;
        off = 4;
      } else {
        field(c, y, x, width, off, 3, dot);
        off += 3;
      }
    }
    style(color, A_NORMAL);
    field(c, y++, x, width, off, width, status);
  }
  return y;
}

static void quota_card(
    canvas_t *c, const ai_provider_usage_t *p, int row, int x, int width, int height, double now
) {
  style(TRACK, A_NORMAL);
  card_border(c, row, x, width, true);
  for (int j = 1; j < height - 1; ++j) {
    cell(c, row + j, x, 1, unicode_ui ? "│" : "|");
    cell(c, row + j, x + width - 1, 1, unicode_ui ? "│" : "|");
  }
  card_border(c, row + height - 1, x, width, false);
  card_title(c, p, row, x, width);
  card_rows(c, p, row + 1, x, width, now);
  style(MUTED, A_NORMAL);
}

void render_overview(canvas_t *c, const ai_provider_usage_t *const *chosen, int count) {
  ai_token_stats_t total = {0};
  for (int i = 0; i < count; ++i) ai_token_stats_add(&total, &chosen[i]->totals);
  int columns = c->width >= 120 && count > 1 ? count : 1;
  int width = (c->width - 4 - (columns - 1) * 2) / columns;
  double now = time(NULL);
  for (int i = 0; i < count;) {
    int n = count - i < columns ? count - i : columns;
    /* A canvas of height 0 draws nothing, so this only measures. */
    canvas_t measure = *c;
    measure.height = 0;
    int card_height = 0;
    for (int j = 0; j < n; ++j) {
      int h = card_rows(&measure, chosen[i + j], 0, 0, width, now) + 2;
      if (h > card_height) card_height = h;
    }
    for (int j = 0; j < n; ++j)
      quota_card(c, chosen[i + j], c->line, 2 + j * (width + 2), width, card_height, now);
    c->line += card_height;
    i += n;
  }
  line(c, "%s", "");
  stats_header(c, "Sessions");
  for (int i = 0; i < count; ++i) {
    char label[32];
    snprintf(label, sizeof(label), "%d", chosen[i]->sessions_count);
    stats_line(c, chosen[i]->provider, label, &chosen[i]->totals);
  }
  style(MUTED, A_NORMAL);
  if (!count) line(c, "No usage recorded for this provider and time range.");
  else {
    line(c, "%s", "");
    stats_line(c, "TOTAL", "", &total);
  }
}
