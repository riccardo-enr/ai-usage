#ifndef _XOPEN_SOURCE
#define _XOPEN_SOURCE 700
#endif
#define _POSIX_C_SOURCE 200809L
#include "tui.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>
#include <wctype.h>

bool unicode_ui, color_ui;
static short saved_palette[10][3];
static bool palette_changed[10];

void init_theme(void) {
  start_color();
  int background = use_default_colors() == OK ? -1 : COLOR_BLACK;
  const int rgb[][3] = {
      {166, 173, 200},
      {250, 179, 135},
      {137, 180, 250},
      {166, 227, 161},
      {249, 226, 175},
      {243, 139, 168},
      {205, 214, 244},
      {108, 112, 134},
      {49, 50, 68},
      {203, 147, 245}
  };
  short colors[] = {146, 216, 111, 151, 223, 211, 189, 242, 236, 181};
  if (COLORS >= 256 && can_change_color()) {
    for (int i = 0; i < 10; ++i) {
      short slot = (short)(240 + i);
      if (color_content(slot, &saved_palette[i][0], &saved_palette[i][1], &saved_palette[i][2]) == OK &&
          init_color(
              slot,
              (short)(rgb[i][0] * 1000 / 255),
              (short)(rgb[i][1] * 1000 / 255),
              (short)(rgb[i][2] * 1000 / 255)
          ) == OK) {
        palette_changed[i] = true;
        colors[i] = slot;
      }
    }
  } else if (COLORS < 256) {
    short basic[] = {
        COLOR_WHITE,
        COLOR_YELLOW,
        COLOR_BLUE,
        COLOR_GREEN,
        COLOR_YELLOW,
        COLOR_RED,
        COLOR_WHITE,
        COLOR_WHITE,
        COLOR_BLACK,
        COLOR_MAGENTA
    };
    memcpy(colors, basic, sizeof(colors));
    if (background == -1) colors[0] = colors[6] = -1;
  }
  for (int i = 0; i < 8; ++i) init_pair((short)(i + 1), colors[i], (short)background);
  init_pair(TAB, colors[2], colors[8]);
}

void restore_theme(void) {
  for (int i = 0; i < 10; ++i)
    if (palette_changed[i])
      init_color((short)(240 + i), saved_palette[i][0], saved_palette[i][1], saved_palette[i][2]);
}

int provider_color(const char *name) {
  return !strcmp(name, "claude") ? CLAUDE : !strcmp(name, "codex") ? CODEX : ANTIGRAVITY;
}

void style(int color, int attributes) {
  if (color_ui && COLORS < 256) attributes &= ~A_BOLD;
  if (color == TRACK && (!color_ui || COLORS < 256)) attributes |= A_DIM;
  attrset(attributes | (color_ui ? COLOR_PAIR(color) : 0));
}

void put_text(int row, int col, int width, const char *text) {
  if (width <= 0 || row < 0 || row >= LINES || col < 0 || col >= COLS) return;
  int limit = width < COLS - col ? width : COLS - col;
  move(row, col);
  mbstate_t state = {0};
  int cells = 0;
  while (*text && cells < limit) {
    wchar_t ch;
    size_t bytes = mbrtowc(&ch, text, MB_CUR_MAX, &state);
    if (bytes == (size_t)-1 || bytes == (size_t)-2) {
      memset(&state, 0, sizeof(state));
      ch = L'?';
      bytes = 1;
    } else if (!bytes) break;
    int n = wcwidth(ch);
    if (!iswprint(ch) || n < 0 || (n == 0 && cells == 0)) {
      ch = L'?';
      n = 1;
    }
    if (cells + n > limit) break;
    wchar_t out[2] = {ch, 0};
    addwstr(out);
    cells += n;
    text += bytes;
  }
}

void safe_print(int row, int width, const char *text) {
  put_text(row, 0, width - 1, text);
}

void cell(canvas_t *c, int logical_row, int col, int width, const char *text) {
  int row = logical_row - c->offset;
  if (row >= 0 && row < c->height) put_text(row + BODY_TOP, col, width, text);
}

void line(canvas_t *c, const char *format, ...) {
  char text[2048];
  va_list args;
  va_start(args, format);
  vsnprintf(text, sizeof(text), format, args);
  va_end(args);
  cell(c, c->line++, 2, c->width - 4, text);
}

void fmt_age(double seconds, char *out, size_t cap) {
  long s = seconds > 0 ? (long)seconds : 0;
  if (s < 60) snprintf(out, cap, "just now");
  else if (s < 3600) snprintf(out, cap, "%ldm ago", s / 60);
  else if (s < 86400) snprintf(out, cap, "%ldh ago", s / 3600);
  else snprintf(out, cap, "%ldd ago", s / 86400);
}
