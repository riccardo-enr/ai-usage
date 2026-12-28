#ifndef AI_USAGE_TUI_H
#define AI_USAGE_TUI_H

#include "ai_usage/core.h"

#include <curses.h>
#include <stdbool.h>
#include <stddef.h>

/* First screen row of the body: tabs, totals and a blank line are above it. */
#define BODY_TOP 3

/* The scrollable body: rows are logical, offset is the first visible one. */
typedef struct {
  int offset, line, height, width;
} canvas_t;

enum { MUTED = 1, CLAUDE, CODEX, ANTIGRAVITY, WARNING, DANGER, HEADING, TRACK, TAB };
enum { VIEW_OVERVIEW, VIEW_MODELS, VIEW_DAILY, VIEW_SESSIONS };

/* tui_draw.c */
extern bool unicode_ui, color_ui;
void init_theme(void);
void restore_theme(void);
int provider_color(const char *name);
void style(int color, int attributes);
void put_text(int row, int col, int width, const char *text);
void safe_print(int row, int width, const char *text);
void cell(canvas_t *c, int row, int x, int width, const char *text);
void line(canvas_t *c, const char *format, ...) __attribute__((format(printf, 2, 3)));
/* "just now", "5m ago", "3h ago", "2d ago" */
void fmt_age(double seconds, char *out, size_t cap);

/* tui_tables.c */
void stats_line(canvas_t *c, const char *provider, const char *key, const ai_token_stats_t *s);
void stats_header(canvas_t *c, const char *key);
void render_table(canvas_t *c, const ai_provider_usage_t *const *chosen, int count, int view);

/* tui_overview.c */
void render_overview(canvas_t *c, const ai_provider_usage_t *const *chosen, int count);

#endif
