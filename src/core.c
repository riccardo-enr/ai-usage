#define _GNU_SOURCE
#include "ai_usage/core.h"

#include <ctype.h>
#include <curl/curl.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <glob.h>
#include <math.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <sqlite3.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

typedef struct {
  const char *p;
  const char *end;
} jspan_t;

typedef struct {
  char *buf;
  size_t len;
  size_t cap;
} strbuf_t;

static void sb_init(strbuf_t *sb, size_t initial_cap) {
  sb->cap = initial_cap ? initial_cap : 4096;
  sb->buf = malloc(sb->cap);
  sb->len = 0;
  if (sb->buf) sb->buf[0] = '\0';
}

static void sb_ensure(strbuf_t *sb, size_t extra) {
  if (!sb->buf) return;
  if (sb->len + extra + 1 <= sb->cap) return;
  size_t ncap = sb->cap * 2;
  while (ncap < sb->len + extra + 1) ncap *= 2;
  char *nb = realloc(sb->buf, ncap);
  if (!nb) {
    free(sb->buf);
    sb->buf = NULL;
    return;
  }
  sb->buf = nb;
  sb->cap = ncap;
}

static void sb_append(strbuf_t *sb, const char *s, size_t n) {
  if (!sb->buf || !n) return;
  sb_ensure(sb, n);
  if (!sb->buf) return;
  memcpy(sb->buf + sb->len, s, n);
  sb->len += n;
  sb->buf[sb->len] = '\0';
}

static void sb_puts(strbuf_t *sb, const char *s) {
  sb_append(sb, s, strlen(s));
}

static void sb_printf(strbuf_t *sb, const char *fmt, ...) {
  if (!sb->buf) return;
  va_list ap, ap2;
  va_start(ap, fmt);
  va_copy(ap2, ap);
  int needed = vsnprintf(NULL, 0, fmt, ap);
  va_end(ap);
  if (needed < 0) {
    va_end(ap2);
    return;
  }
  sb_ensure(sb, (size_t)needed);
  if (sb->buf) {
    vsnprintf(sb->buf + sb->len, sb->cap - sb->len, fmt, ap2);
    sb->len += (size_t)needed;
  }
  va_end(ap2);
}

static void sb_json_str(strbuf_t *sb, const char *s) {
  sb_puts(sb, "\"");
  for (const unsigned char *p = (const unsigned char *)(s ? s : ""); *p; ++p) {
    unsigned char c = *p;
    if (c == '"') sb_puts(sb, "\\\"");
    else if (c == '\\') sb_puts(sb, "\\\\");
    else if (c == '\b') sb_puts(sb, "\\b");
    else if (c == '\f') sb_puts(sb, "\\f");
    else if (c == '\n') sb_puts(sb, "\\n");
    else if (c == '\r') sb_puts(sb, "\\r");
    else if (c == '\t') sb_puts(sb, "\\t");
    else if (c < 0x20 || c >= 0x7f) sb_printf(sb, "\\u%04x", (unsigned int)c);
    else sb_append(sb, (const char *)p, 1);
  }
  sb_puts(sb, "\"");
}

static const char *skip_ws(const char *p, const char *end) {
  while (p < end && (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n')) ++p;
  return p;
}

static const char *skip_string(const char *p, const char *end) {
  if (p >= end || *p != '"') return end;
  ++p;
  while (p < end) {
    if (*p == '\\') {
      p += 2;
      continue;
    }
    if (*p == '"') return p + 1;
    ++p;
  }
  return end;
}

static const char *skip_value(const char *p, const char *end) {
  p = skip_ws(p, end);
  if (p >= end) return end;
  if (*p == '"') return skip_string(p, end);
  if (*p == '{' || *p == '[') {
    char open_c = *p;
    char close_c = (open_c == '{') ? '}' : ']';
    int depth = 1;
    ++p;
    while (p < end && depth > 0) {
      if (*p == '"') {
        p = skip_string(p, end);
      } else {
        if (*p == open_c) ++depth;
        else if (*p == close_c) --depth;
        ++p;
      }
    }
    return p;
  }
  while (p < end && *p != ',' && *p != '}' && *p != ']' && *p != ' ' && *p != '\t' && *p != '\r' && *p != '\n'
  ) {
    ++p;
  }
  return p;
}

static bool jspan_key_eq(jspan_t raw_str, const char *key) {
  if (raw_str.end - raw_str.p < 2 || *raw_str.p != '"' || *(raw_str.end - 1) != '"') return false;
  size_t klen = strlen(key);
  size_t slen = (size_t)(raw_str.end - raw_str.p - 2);
  return slen == klen && memcmp(raw_str.p + 1, key, klen) == 0;
}

static bool jobj_find(jspan_t obj, const char *key, jspan_t *out) {
  const char *p = skip_ws(obj.p, obj.end);
  if (p >= obj.end || *p != '{') return false;
  ++p;
  while (p < obj.end) {
    p = skip_ws(p, obj.end);
    if (p >= obj.end || *p == '}') return false;
    if (*p == ',') {
      ++p;
      continue;
    }
    if (*p != '"') return false;
    const char *ks = p;
    const char *ke = skip_string(p, obj.end);
    jspan_t kspan = {ks, ke};
    p = skip_ws(ke, obj.end);
    if (p >= obj.end || *p != ':') return false;
    p = skip_ws(p + 1, obj.end);
    const char *vs = p;
    const char *ve = skip_value(p, obj.end);
    if (jspan_key_eq(kspan, key)) {
      if (out) {
        out->p = vs;
        out->end = ve;
      }
      return true;
    }
    p = ve;
  }
  return false;
}

static bool jspan_is_null(jspan_t s) {
  return (s.end - s.p == 4) && memcmp(s.p, "null", 4) == 0;
}

static void jspan_unquote(jspan_t s, char *dst, size_t dst_cap) {
  if (!dst_cap) return;
  dst[0] = '\0';
  if (s.end - s.p < 2 || *s.p != '"' || *(s.end - 1) != '"') return;
  const char *p = s.p + 1;
  const char *end = s.end - 1;
  size_t o = 0;
  while (p < end && o + 1 < dst_cap) {
    if (*p == '\\' && p + 1 < end) {
      ++p;
      char c = *p++;
      if (c == 'n') dst[o++] = '\n';
      else if (c == 'r') dst[o++] = '\r';
      else if (c == 't') dst[o++] = '\t';
      else if (c == '"' || c == '\\' || c == '/') dst[o++] = c;
      else if (c == 'u' && p + 4 <= end) {
        p += 4;
        dst[o++] = '?';
      } else {
        dst[o++] = c;
      }
    } else {
      dst[o++] = *p++;
    }
  }
  dst[o] = '\0';
}

static bool jobj_get_str(jspan_t obj, const char *key, char *dst, size_t dst_cap) {
  jspan_t v;
  if (!jobj_find(obj, key, &v) || jspan_is_null(v)) return false;
  if (v.end - v.p < 2 || *v.p != '"') return false;
  jspan_unquote(v, dst, dst_cap);
  return true;
}

static int64_t jobj_get_i64(jspan_t obj, const char *key, int64_t def_val) {
  jspan_t v;
  if (!jobj_find(obj, key, &v) || jspan_is_null(v) || v.p >= v.end) return def_val;
  char tmp[64];
  size_t n = (size_t)(v.end - v.p);
  if (n >= sizeof(tmp)) n = sizeof(tmp) - 1;
  memcpy(tmp, v.p, n);
  tmp[n] = '\0';
  char *ep = NULL;
  long long val = strtoll(tmp, &ep, 10);
  return (ep == tmp) ? def_val : (int64_t)val;
}

static bool jobj_get_double(jspan_t obj, const char *key, double *out) {
  jspan_t v;
  if (!jobj_find(obj, key, &v) || jspan_is_null(v) || v.p >= v.end) return false;
  char tmp[64];
  size_t n = (size_t)(v.end - v.p);
  if (n >= sizeof(tmp)) n = sizeof(tmp) - 1;
  memcpy(tmp, v.p, n);
  tmp[n] = '\0';
  char *ep = NULL;
  double val = strtod(tmp, &ep);
  if (ep == tmp) return false;
  *out = val;
  return true;
}

static bool parse_iso_ts(const char *s, double *out) {
  if (!s || !*s) return false;
  while (*s == ' ') ++s;
  int Y, M, D, h, m, sec;
  int n = 0;
  if (sscanf(s, "%d-%d-%dT%d:%d:%d%n", &Y, &M, &D, &h, &m, &sec, &n) < 6 &&
      sscanf(s, "%d-%d-%d %d:%d:%d%n", &Y, &M, &D, &h, &m, &sec, &n) < 6) {
    return false;
  }
  const char *p = s + n;
  double frac = 0.0;
  if (*p == '.') {
    ++p;
    double scale = 0.1;
    while (isdigit((unsigned char)*p)) {
      frac += (*p - '0') * scale;
      scale *= 0.1;
      ++p;
    }
  }
  struct tm tm_val;
  memset(&tm_val, 0, sizeof(tm_val));
  tm_val.tm_year = Y - 1900;
  tm_val.tm_mon = M - 1;
  tm_val.tm_mday = D;
  tm_val.tm_hour = h;
  tm_val.tm_min = m;
  tm_val.tm_sec = sec;

  if (*p == 'Z' || *p == 'z') {
    time_t t = timegm(&tm_val);
    if (t == (time_t)-1) return false;
    *out = (double)t + frac;
    return true;
  }
  if (*p == '+' || *p == '-') {
    int sign = (*p == '-') ? -1 : 1;
    int tzh = 0, tzm = 0;
    if (sscanf(p + 1, "%d:%d", &tzh, &tzm) >= 1) {
      time_t t = timegm(&tm_val);
      if (t == (time_t)-1) return false;
      *out = (double)t - sign * (tzh * 3600 + tzm * 60) + frac;
      return true;
    }
  }
  tm_val.tm_isdst = -1;
  time_t t = mktime(&tm_val);
  if (t == (time_t)-1) return false;
  *out = (double)t + frac;
  return true;
}

static void epoch_to_day(double ts, char out[16]) {
  time_t sec = (time_t)ts;
  struct tm tm_val;
  localtime_r(&sec, &tm_val);
  strftime(out, 16, "%Y-%m-%d", &tm_val);
}

int64_t ai_token_stats_total(const ai_token_stats_t *t) {
  return t->input_tokens + t->cache_read_tokens + t->cache_write_tokens + t->output_tokens +
         t->reasoning_tokens;
}

void ai_token_stats_add(ai_token_stats_t *dst, const ai_token_stats_t *src) {
  dst->turns += src->turns;
  dst->input_tokens += src->input_tokens;
  dst->cache_read_tokens += src->cache_read_tokens;
  dst->cache_write_tokens += src->cache_write_tokens;
  dst->output_tokens += src->output_tokens;
  dst->reasoning_tokens += src->reasoning_tokens;
}

bool ai_quota_elapsed_pct(const ai_quota_window_t *qw, double now, double *out_pct) {
  if (!qw->has_reset || qw->window_seconds <= 0) return false;
  double rem = qw->reset_epoch - now;
  if (rem < 0.0) {
    *out_pct = 100.0;
    return true;
  }
  double pct = 100.0 * (1.0 - rem / (double)qw->window_seconds);
  if (pct < 0.0) pct = 0.0;
  if (pct > 100.0) pct = 100.0;
  *out_pct = pct;
  return true;
}

bool ai_quota_projected_pct(const ai_quota_window_t *qw, double now, double *out_pct) {
  double el = 0.0;
  if (!ai_quota_elapsed_pct(qw, now, &el) || el < 1.0) return false;
  *out_pct = qw->used_pct / (el / 100.0);
  return true;
}

bool ai_quota_projected_tokens(const ai_quota_window_t *qw, double now, int64_t *out_tokens) {
  if (!qw->is_token_window || qw->window_tokens <= 0) return false;
  double el = 0.0;
  if (!ai_quota_elapsed_pct(qw, now, &el) || el < 1.0) return false;
  double proj = (double)qw->window_tokens / (el / 100.0);
  *out_tokens = (int64_t)llround(proj);
  return true;
}

void ai_fmt_tokens(int64_t n, char *buf, size_t cap) {
  if (n >= 1000000000LL) {
    snprintf(buf, cap, "%.2fB", (double)n / 1e9);
  } else if (n >= 1000000LL) {
    snprintf(buf, cap, "%.2fM", (double)n / 1e6);
  } else if (n >= 1000LL) {
    snprintf(buf, cap, "%.1fk", (double)n / 1e3);
  } else {
    snprintf(buf, cap, "%lld", (long long)n);
  }
}

void ai_fmt_duration(double seconds, char *buf, size_t cap) {
  if (seconds <= 0.0) {
    snprintf(buf, cap, "now");
    return;
  }
  int m = (int)(seconds / 60.0);
  int h = m / 60;
  int d = h / 24;
  if (d > 0) {
    snprintf(buf, cap, "%dd %dh", d, h % 24);
  } else if (h > 0) {
    snprintf(buf, cap, "%dh %02dm", h, m % 60);
  } else {
    snprintf(buf, cap, "%dm", m);
  }
}

static ai_token_stats_t *keyed_get_or_add(ai_keyed_stats_t **arr, int *n, int *cap, const char *key) {
  for (int i = 0; i < *n; ++i) {
    if (strcmp((*arr)[i].key, key) == 0) return &(*arr)[i].stats;
  }
  if (*n >= *cap) {
    int ncap = (*cap == 0) ? 16 : (*cap * 2);
    ai_keyed_stats_t *na = realloc(*arr, (size_t)ncap * sizeof(ai_keyed_stats_t));
    if (!na) return NULL;
    *arr = na;
    *cap = ncap;
  }
  ai_keyed_stats_t *ent = &(*arr)[(*n)++];
  memset(ent, 0, sizeof(*ent));
  snprintf(ent->key, sizeof(ent->key), "%s", key);
  return &ent->stats;
}

static ai_session_info_t *session_get_or_add(ai_provider_usage_t *pu, const char *sid) {
  for (int i = 0; i < pu->n_sessions; ++i) {
    if (strcmp(pu->sessions[i].session_id, sid) == 0) return &pu->sessions[i];
  }
  if (pu->n_sessions >= pu->cap_sessions) {
    int ncap = (pu->cap_sessions == 0) ? 32 : (pu->cap_sessions * 2);
    ai_session_info_t *ns = realloc(pu->sessions, (size_t)ncap * sizeof(ai_session_info_t));
    if (!ns) return NULL;
    pu->sessions = ns;
    pu->cap_sessions = ncap;
  }
  ai_session_info_t *s = &pu->sessions[pu->n_sessions++];
  memset(s, 0, sizeof(*s));
  snprintf(s->provider, sizeof(s->provider), "%s", pu->provider);
  snprintf(s->session_id, sizeof(s->session_id), "%s", sid);
  return s;
}

static int64_t record_turn(
    ai_provider_usage_t *pu,
    double ts,
    const char *model,
    int64_t inp,
    int64_t cache_r,
    int64_t cache_w,
    int64_t out,
    int64_t reas
) {
  ai_token_stats_t step = {
      .turns = 1,
      .input_tokens = inp > 0 ? inp : 0,
      .cache_read_tokens = cache_r > 0 ? cache_r : 0,
      .cache_write_tokens = cache_w > 0 ? cache_w : 0,
      .output_tokens = out > 0 ? out : 0,
      .reasoning_tokens = reas > 0 ? reas : 0,
  };
  ai_token_stats_add(&pu->totals, &step);
  const char *mkey = (model && *model) ? model : "unknown";
  ai_token_stats_t *ms = keyed_get_or_add(&pu->by_model, &pu->n_models, &pu->cap_models, mkey);
  if (ms) ai_token_stats_add(ms, &step);
  char dkey[16];
  epoch_to_day(ts, dkey);
  ai_token_stats_t *ds = keyed_get_or_add(&pu->by_day, &pu->n_days, &pu->cap_days, dkey);
  if (ds) ai_token_stats_add(ds, &step);
  return ai_token_stats_total(&step);
}

static sqlite3 *open_sqlite_ro(const char *path) {
  char uri[1100];
  sqlite3 *db = NULL;
  snprintf(uri, sizeof(uri), "file:%s?mode=ro", path);
  if (sqlite3_open_v2(uri, &db, SQLITE_OPEN_READONLY | SQLITE_OPEN_URI, NULL) == SQLITE_OK) return db;
  if (db) sqlite3_close(db);
  db = NULL;
  /* Read-only sandbox mounts cannot create -shm files for WAL databases without immutable=1. */
  snprintf(uri, sizeof(uri), "file:%s?immutable=1", path);
  if (sqlite3_open_v2(uri, &db, SQLITE_OPEN_READONLY | SQLITE_OPEN_URI, NULL) == SQLITE_OK) return db;
  if (db) sqlite3_close(db);
  return NULL;
}

/* Anthropic's OAuth usage endpoint (what Claude Code's /usage shows). The raw reply is cached on disk so the
 * CLI, TUI and GTK share one request per CLAUDE_USAGE_TTL seconds. */
#define CLAUDE_USAGE_URL "https://api.anthropic.com/api/oauth/usage"
#define CLAUDE_USAGE_TTL 300

/* st (optional) describes the file that was read, even if path is replaced meanwhile. */
static char *slurp(const char *path, struct stat *st) {
  FILE *f = fopen(path, "rb");
  if (!f) return NULL;
  if (st && fstat(fileno(f), st) != 0) {
    fclose(f);
    return NULL;
  }
  strbuf_t sb;
  sb_init(&sb, 4096);
  char chunk[4096];
  size_t n;
  while ((n = fread(chunk, 1, sizeof(chunk), f)) > 0) sb_append(&sb, chunk, n);
  fclose(f);
  return sb.buf;
}

/* $XDG_CACHE_HOME/ai-usage/<name> (fallback ~/.cache/ai-usage); dir is created on write. */
static void cache_path(const char *name, char dir[1024], char path[1100]) {
  const char *xdg = getenv("XDG_CACHE_HOME");
  const char *home = getenv("HOME");
  if (xdg && *xdg) snprintf(dir, 1024, "%.1000s/ai-usage", xdg);
  else snprintf(dir, 1024, "%.990s/.cache/ai-usage", home ? home : ".");
  snprintf(path, 1100, "%.1000s/%s", dir, name);
}

static bool cache_write(const char *dir, const char *path, const strbuf_t *body) {
  char tmp[1200];
  snprintf(tmp, sizeof(tmp), "%s.tmp.XXXXXX", path);
  mkdir(dir, 0700);
  int fd = mkostemp(tmp, O_CLOEXEC);
  if (fd < 0) return false;
  FILE *f = fdopen(fd, "wb");
  if (!f) {
    close(fd);
    unlink(tmp);
    return false;
  }
  bool ok = fwrite(body->buf, 1, body->len, f) == body->len;
  ok = fclose(f) == 0 && ok && rename(tmp, path) == 0;
  if (!ok) unlink(tmp);
  return ok;
}

static size_t curl_sink(char *p, size_t size, size_t n, void *ud) {
  sb_append(ud, p, size * n);
  return size * n;
}

static pthread_once_t curl_init_once = PTHREAD_ONCE_INIT;
static void init_curl_global(void) {
  curl_global_init(CURL_GLOBAL_DEFAULT);
}

static bool cancelled(const volatile sig_atomic_t *cancel) {
  return cancel && __atomic_load_n(cancel, __ATOMIC_RELAXED);
}

static int curl_progress_cb(
    void *clientp, curl_off_t dltotal, curl_off_t dlnow, curl_off_t ultotal, curl_off_t ulnow
) {
  (void)dltotal;
  (void)dlnow;
  (void)ultotal;
  (void)ulnow;
  return cancelled(clientp) ? 1 : 0;
}

static bool claude_read_oauth_token(const char *base_dir, char *token, size_t cap) {
  if (!cap) return false;
  token[0] = '\0';
  char path[1100];
  snprintf(path, sizeof(path), "%s/.credentials.json", base_dir);
  char *cred = slurp(path, NULL);
  if (!cred) return false;
  jspan_t croot = {cred, cred + strlen(cred)}, oauth;
  if (jobj_find(croot, "claudeAiOauth", &oauth)) jobj_get_str(oauth, "accessToken", token, cap);
  free(cred);
  return token[0] != '\0';
}

static bool claude_api_fetch(const char *token, strbuf_t *body, const volatile sig_atomic_t *cancel) {
  if (cancelled(cancel)) return false;
  pthread_once(&curl_init_once, init_curl_global);
  CURL *c = curl_easy_init();
  if (!c) return false;
  char auth[600];
  snprintf(auth, sizeof(auth), "Authorization: Bearer %s", token);
  struct curl_slist *h = curl_slist_append(NULL, auth);
  h = curl_slist_append(h, "anthropic-beta: oauth-2025-04-20");
  curl_easy_setopt(c, CURLOPT_URL, CLAUDE_USAGE_URL);
  curl_easy_setopt(c, CURLOPT_HTTPHEADER, h);
  curl_easy_setopt(c, CURLOPT_USERAGENT, "ai-usage");
  curl_easy_setopt(c, CURLOPT_CONNECTTIMEOUT, 5L);
  curl_easy_setopt(c, CURLOPT_TIMEOUT, 10L);
  curl_easy_setopt(c, CURLOPT_NOSIGNAL, 1L);
  curl_easy_setopt(c, CURLOPT_WRITEFUNCTION, curl_sink);
  curl_easy_setopt(c, CURLOPT_WRITEDATA, body);
  if (cancel) {
    curl_easy_setopt(c, CURLOPT_NOPROGRESS, 0L);
    curl_easy_setopt(c, CURLOPT_XFERINFOFUNCTION, curl_progress_cb);
    curl_easy_setopt(c, CURLOPT_XFERINFODATA, (void *)(uintptr_t)cancel);
  }
  long code = 0;
  bool ok = curl_easy_perform(c) == CURLE_OK &&
            curl_easy_getinfo(c, CURLINFO_RESPONSE_CODE, &code) == CURLE_OK && code == 200 && body->buf &&
            body->len > 0;
  curl_slist_free_all(h);
  curl_easy_cleanup(c);
  return ok;
}

static bool claude_api_window(
    jspan_t obj, const char *pct_key, ai_quota_window_t *q, double updated, bool stale
) {
  char iso[64];
  if (!jobj_get_double(obj, pct_key, &q->used_pct)) return false;
  q->has_reset = jobj_get_str(obj, "resets_at", iso, sizeof(iso)) && parse_iso_ts(iso, &q->reset_epoch);
  q->has_updated = true;
  q->updated_epoch = updated;
  q->is_stale = stale;
  return true;
}

static void claude_api_quota(ai_provider_usage_t *pu, const char *base_dir, ai_quota_window_t *scoped, int *n_scoped) {
  char token[512];
  if (!claude_read_oauth_token(base_dir, token, sizeof(token))) return;

  char dir[1024], path[1100];
  cache_path("claude-usage.json", dir, path);

  struct stat st;
  char *buf = slurp(path, &st);
  if (!buf) return;
  time_t wall_now = time(NULL);
  bool stale = (wall_now - st.st_mtime) >= CLAUDE_USAGE_TTL;
  double updated = (double)st.st_mtime;
  jspan_t root = {buf, buf + strlen(buf)}, w;
  static const struct {
    const char *key, *label;
    int seconds;
  } windows[] = {{"five_hour", "5h", 5 * 3600}, {"seven_day", "7d", 7 * 86400}};
  for (int i = 0; i < 2; ++i) {
    ai_quota_window_t *q = &pu->quotas[pu->n_quotas];
    memset(q, 0, sizeof(*q));
    if (!jobj_find(root, windows[i].key, &w) || !claude_api_window(w, "utilization", q, updated, stale)) continue;
    snprintf(q->label, sizeof(q->label), "%s", windows[i].label);
    q->window_seconds = windows[i].seconds;
    ++pu->n_quotas;
  }

  /* Per-model weekly limits (e.g. Fable): limits = [{kind: "weekly_scoped", percent, resets_at, scope.model}]. */
  jspan_t arr = {NULL, NULL};
  const char *p = jobj_find(root, "limits", &arr) ? skip_ws(arr.p, arr.end) : arr.end;
  if (p < arr.end && *p == '[') ++p;
  while (p < arr.end && *n_scoped < 2) {
    p = skip_ws(p, arr.end);
    if (p >= arr.end || *p == ']') break;
    if (*p == ',') {
      ++p;
      continue;
    }
    const char *ve = skip_value(p, arr.end);
    if (ve <= p) break;
    jspan_t item = {p, ve}, scope, model;
    char kind[32], name[16];
    ai_quota_window_t *q = &scoped[*n_scoped];
    memset(q, 0, sizeof(*q));
    if (jobj_get_str(item, "kind", kind, sizeof(kind)) && !strcmp(kind, "weekly_scoped") &&
        jobj_find(item, "scope", &scope) && jobj_find(scope, "model", &model) &&
        jobj_get_str(model, "display_name", name, sizeof(name)) && *name &&
        claude_api_window(item, "percent", q, updated, stale)) {
      snprintf(q->label, sizeof(q->label), "7d %.12s", name);
      q->window_seconds = 7 * 86400;
      ++*n_scoped;
    }
    p = ve;
  }
  if (pu->n_quotas > 0) snprintf(pu->quota_note, sizeof(pu->quota_note), "Claude usage API");
  free(buf);
}

static void claude_history_quota(ai_provider_usage_t *pu, const char *base_dir) {
  int live_count = pu->n_quotas;
  bool need_5h = live_count == 0 || strcmp(pu->quotas[0].label, "7d") == 0;
  bool need_7d = live_count == 0 || strcmp(pu->quotas[0].label, "5h") == 0;
  ai_quota_window_t history[] = {
      {.label = "5h", .window_seconds = 5 * 3600, .from_history = true},
      {.label = "7d", .window_seconds = 7 * 86400, .from_history = true},
  };
  const bool needed[] = {need_5h, need_7d};
  const char *pct_keys[] = {"pct", "pct7"};
  const char *reset_keys[] = {"reset", "reset7"};
  bool found[2] = {false, false};

  char hist_path[1024];
  snprintf(hist_path, sizeof(hist_path), "%s/usage-history.jsonl", base_dir);
  FILE *f = fopen(hist_path, "rb");
  if (f) {
    char *line = NULL;
    size_t cap = 0;
    ssize_t len;
    while ((len = getline(&line, &cap, f)) >= 0) {
      jspan_t root = {line, line + len};
      for (int w = 0; w < 2; ++w) {
        ai_quota_window_t *q = &history[w];
        if (!needed[w] || !jobj_get_double(root, pct_keys[w], &q->used_pct)) continue;
        q->has_reset = jobj_get_double(root, reset_keys[w], &q->reset_epoch);
        q->has_updated = jobj_get_double(root, "t", &q->updated_epoch);
        found[w] = true;
      }
    }
    free(line);
    fclose(f);
  }
  for (int w = 0; w < 2; ++w) {
    if (found[w]) pu->quotas[pu->n_quotas++] = history[w];
  }
  if (pu->n_quotas > live_count) {
    snprintf(
        pu->quota_note,
        sizeof(pu->quota_note),
        "%s",
        live_count ? "usage API + saved history" : "usage-history.jsonl"
    );
  } else if (pu->n_quotas == 0) {
    snprintf(pu->quota_note, sizeof(pu->quota_note), "unavailable");
  }
}

static void claude_quota(ai_provider_usage_t *pu, const char *base_dir) {
  ai_quota_window_t scoped[2];
  int n_scoped = 0;
  claude_api_quota(pu, base_dir, scoped, &n_scoped);
  if (pu->n_quotas < 2) claude_history_quota(pu, base_dir);
  for (int i = 0; i < n_scoped; ++i) pu->quotas[pu->n_quotas++] = scoped[i];
}

static void claude_apply_turn(
    ai_provider_usage_t *pu,
    double ts,
    const char *model,
    const char *sid,
    const char *cwd,
    int64_t inp,
    int64_t cache_r,
    int64_t cache_w,
    int64_t out_tok,
    int64_t reas,
    int *last_sidx
) {
  int64_t tok = record_turn(pu, ts, model, inp, cache_r, cache_w, out_tok, reas);
  ai_session_info_t *s = NULL;
  if (last_sidx && *last_sidx >= 0 && *last_sidx < pu->n_sessions &&
      strcmp(pu->sessions[*last_sidx].session_id, sid) == 0) {
    s = &pu->sessions[*last_sidx];
  } else {
    s = session_get_or_add(pu, sid);
    if (s && last_sidx) *last_sidx = (int)(s - pu->sessions);
  }
  if (!s) return;
  if (s->turns == 0) {
    s->updated_epoch = ts;
    snprintf(s->cwd, sizeof(s->cwd), "%s", cwd);
    snprintf(s->model, sizeof(s->model), "%s", model);
    s->turns = 1;
    s->total_tokens = tok;
  } else {
    s->turns += 1;
    s->total_tokens += tok;
    if (ts >= s->updated_epoch) {
      s->updated_epoch = ts;
      snprintf(s->model, sizeof(s->model), "%s", model);
      snprintf(s->cwd, sizeof(s->cwd), "%s", cwd);
    }
  }
}

static bool claude_parse_file(
    const char *jpath,
    const struct stat *st,
    char **line,
    size_t *line_cap,
    sqlite3_stmt *ins_stmt,
    ai_provider_usage_t *pu,
    double cutoff_epoch,
    int *last_sidx
) {
  FILE *f = fopen(jpath, "r");
  if (!f) return false;

  char(*seen_ids)[64] = NULL;
  int n_seen = 0, cap_seen = 0;

  char stem[128] = "";
  char parent_name[256] = "";
  const char *slash = strrchr(jpath, '/');
  if (slash) {
    snprintf(stem, sizeof(stem), "%s", slash + 1);
    char *dot = strrchr(stem, '.');
    if (dot) *dot = '\0';
    const char *pstart = slash;
    while (pstart > jpath && *(pstart - 1) != '/') --pstart;
    size_t plen = (size_t)(slash - pstart);
    if (plen >= sizeof(parent_name)) plen = sizeof(parent_name) - 1;
    memcpy(parent_name, pstart, plen);
    parent_name[plen] = '\0';
  }

  bool ok = true;
  ssize_t llen;
  while ((llen = getline(line, line_cap, f)) > 0) {
    if (!strstr(*line, "\"assistant\"") || !strstr(*line, "\"usage\"")) continue;
    jspan_t root = {*line, *line + llen};
    char ltype[32];
    if (!jobj_get_str(root, "type", ltype, sizeof(ltype)) || strcmp(ltype, "assistant") != 0) continue;
    jspan_t msg, usage;
    if (!jobj_find(root, "message", &msg) || !jobj_find(msg, "usage", &usage)) continue;

    char mid[64];
    if (jobj_get_str(msg, "id", mid, sizeof(mid)) && *mid) {
      bool dup = false;
      for (int k = 0; k < n_seen; ++k) {
        if (strcmp(seen_ids[k], mid) == 0) {
          dup = true;
          break;
        }
      }
      if (dup) continue;
      if (n_seen >= cap_seen) {
        int ncap = cap_seen ? cap_seen * 2 : 64;
        void *np = realloc(seen_ids, (size_t)ncap * sizeof(*seen_ids));
        if (np) {
          seen_ids = np;
          cap_seen = ncap;
        }
      }
      if (n_seen < cap_seen) {
        snprintf(seen_ids[n_seen++], 64, "%s", mid);
      }
    }

    char ts_str[64];
    double ts = (double)st->st_mtime;
    if (jobj_get_str(root, "timestamp", ts_str, sizeof(ts_str))) {
      parse_iso_ts(ts_str, &ts);
    }
    if (!ins_stmt && cutoff_epoch > 0.0 && ts < cutoff_epoch) continue;

    char model[128] = "claude";
    jobj_get_str(msg, "model", model, sizeof(model));
    int64_t inp = jobj_get_i64(usage, "input_tokens", 0);
    int64_t cache_r = jobj_get_i64(usage, "cache_read_input_tokens", 0);
    int64_t cache_w = jobj_get_i64(usage, "cache_creation_input_tokens", 0);
    int64_t out = jobj_get_i64(usage, "output_tokens", 0);
    int64_t reas = 0;
    jspan_t details;
    if (jobj_find(usage, "output_tokens_details", &details)) {
      reas = jobj_get_i64(details, "thinking_tokens", 0);
    }
    reas = reas > 0 && out > 0 ? (reas < out ? reas : out) : 0;
    int64_t out_tok = out - reas;

    char sid[128];
    if (!jobj_get_str(root, "sessionId", sid, sizeof(sid)) || !*sid) {
      snprintf(sid, sizeof(sid), "%s", stem);
    }
    char cwd[512];
    if (!jobj_get_str(root, "cwd", cwd, sizeof(cwd)) || !*cwd) {
      snprintf(cwd, sizeof(cwd), "%s", parent_name);
    }

    if (ins_stmt) {
      sqlite3_reset(ins_stmt);
      sqlite3_bind_text(ins_stmt, 1, jpath, -1, SQLITE_STATIC);
      sqlite3_bind_double(ins_stmt, 2, ts);
      sqlite3_bind_text(ins_stmt, 3, model, -1, SQLITE_TRANSIENT);
      sqlite3_bind_text(ins_stmt, 4, sid, -1, SQLITE_TRANSIENT);
      sqlite3_bind_text(ins_stmt, 5, cwd, -1, SQLITE_TRANSIENT);
      sqlite3_bind_int64(ins_stmt, 6, inp);
      sqlite3_bind_int64(ins_stmt, 7, cache_r);
      sqlite3_bind_int64(ins_stmt, 8, cache_w);
      sqlite3_bind_int64(ins_stmt, 9, out_tok);
      sqlite3_bind_int64(ins_stmt, 10, reas);
      if (sqlite3_step(ins_stmt) != SQLITE_DONE) {
        ok = false;
        break;
      }
    } else if (pu) {
      claude_apply_turn(pu, ts, model, sid, cwd, inp, cache_r, cache_w, out_tok, reas, last_sidx);
    }
  }
  free(seen_ids);
  fclose(f);
  return ok;
}

static int log_cache_version(sqlite3 *db) {
  int ver = 0;
  sqlite3_stmt *st = NULL;
  if (sqlite3_prepare_v2(db, "PRAGMA user_version;", -1, &st, NULL) == SQLITE_OK) {
    if (sqlite3_step(st) == SQLITE_ROW) ver = sqlite3_column_int(st, 0);
    sqlite3_finalize(st);
  }
  return ver;
}

static sqlite3 *open_log_cache(void) {
  char dir[1024], path[1100];
  cache_path("log-cache.sqlite", dir, path);
  mkdir(dir, 0700);
  sqlite3 *db = NULL;
  if (sqlite3_open_v2(path, &db, SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE, NULL) != SQLITE_OK) {
    if (db) sqlite3_close(db);
    return NULL;
  }
  sqlite3_busy_timeout(db, 200);
  if (sqlite3_exec(db, "PRAGMA journal_mode=WAL; PRAGMA synchronous=NORMAL;", NULL, NULL, NULL) != SQLITE_OK) {
    sqlite3_close(db);
    return NULL;
  }
  if (log_cache_version(db) != 1) {
    /* Check again under the write lock: another process may have just created and filled the tables. */
    if (sqlite3_exec(db, "BEGIN IMMEDIATE;", NULL, NULL, NULL) != SQLITE_OK) {
      sqlite3_close(db);
      return NULL;
    }
    if (log_cache_version(db) == 1) {
      sqlite3_exec(db, "ROLLBACK;", NULL, NULL, NULL);
      return db;
    }
    const char *schema =
        "DROP TABLE IF EXISTS claude_turns;"
        "DROP TABLE IF EXISTS files;"
        "CREATE TABLE files ("
        "  path TEXT PRIMARY KEY,"
        "  mtime_sec INTEGER NOT NULL,"
        "  mtime_nsec INTEGER NOT NULL,"
        "  size INTEGER NOT NULL"
        ");"
        "CREATE TABLE claude_turns ("
        "  path TEXT NOT NULL,"
        "  ts REAL NOT NULL,"
        "  model TEXT NOT NULL,"
        "  sid TEXT NOT NULL,"
        "  cwd TEXT NOT NULL,"
        "  inp INTEGER NOT NULL,"
        "  cache_r INTEGER NOT NULL,"
        "  cache_w INTEGER NOT NULL,"
        "  out_tok INTEGER NOT NULL,"
        "  reas INTEGER NOT NULL"
        ");"
        "CREATE INDEX idx_claude_turns_path_ts ON claude_turns(path, ts);"
        "PRAGMA user_version = 1;"
        "COMMIT;";
    if (sqlite3_exec(db, schema, NULL, NULL, NULL) != SQLITE_OK) {
      sqlite3_exec(db, "ROLLBACK;", NULL, NULL, NULL);
      sqlite3_close(db);
      return NULL;
    }
  }
  return db;
}

typedef struct {
  const char *path;
  struct stat st;
} claude_file_t;

static void collect_claude(ai_provider_usage_t *pu, const char *base_dir, double cutoff_epoch) {
  snprintf(pu->provider, sizeof(pu->provider), "claude");
  claude_quota(pu, base_dir);

  char pattern[1024];
  snprintf(pattern, sizeof(pattern), "%s/projects/*/*.jsonl", base_dir);
  glob_t g;
  if (glob(pattern, GLOB_NOSORT, NULL, &g) != 0) return;

  claude_file_t *elig = NULL;
  size_t n_elig = 0;
  if (g.gl_pathc > 0) elig = malloc(g.gl_pathc * sizeof(*elig));
  for (size_t i = 0; elig && i < g.gl_pathc; ++i) {
    struct stat st;
    if (stat(g.gl_pathv[i], &st) != 0) continue;
    if (cutoff_epoch > 0.0 && (double)st.st_mtime < cutoff_epoch) continue;
    elig[n_elig].path = g.gl_pathv[i];
    elig[n_elig].st = st;
    ++n_elig;
  }

  char *line = NULL;
  size_t line_cap = 0;
  int last_sidx = -1;
  bool used_cache = false;

  sqlite3 *db = n_elig > 0 ? open_log_cache() : NULL;
  if (db) {
    sqlite3_stmt *sel_file = NULL, *del_turns = NULL, *ins_turn = NULL, *ups_file = NULL, *sel_turns = NULL;
    bool prep_ok =
        sqlite3_prepare_v2(db, "SELECT mtime_sec, mtime_nsec, size FROM files WHERE path = ?", -1, &sel_file, NULL) ==
            SQLITE_OK &&
        sqlite3_prepare_v2(db, "DELETE FROM claude_turns WHERE path = ?", -1, &del_turns, NULL) == SQLITE_OK &&
        sqlite3_prepare_v2(
            db,
            "INSERT INTO claude_turns(path, ts, model, sid, cwd, inp, cache_r, cache_w, out_tok, reas) "
            "VALUES(?, ?, ?, ?, ?, ?, ?, ?, ?, ?)",
            -1,
            &ins_turn,
            NULL
        ) == SQLITE_OK &&
        sqlite3_prepare_v2(
            db,
            "INSERT OR REPLACE INTO files(path, mtime_sec, mtime_nsec, size) VALUES(?, ?, ?, ?)",
            -1,
            &ups_file,
            NULL
        ) == SQLITE_OK &&
        sqlite3_prepare_v2(
            db,
            "SELECT ts, model, sid, cwd, inp, cache_r, cache_w, out_tok, reas "
            "FROM claude_turns WHERE path = ? AND (? <= 0.0 OR ts >= ?)",
            -1,
            &sel_turns,
            NULL
        ) == SQLITE_OK;

    if (prep_ok) {
      size_t *missed = malloc(n_elig * sizeof(*missed));
      size_t n_missed = 0;
      for (size_t i = 0; missed && i < n_elig; ++i) {
        sqlite3_reset(sel_file);
        sqlite3_bind_text(sel_file, 1, elig[i].path, -1, SQLITE_STATIC);
        bool hit = false;
        if (sqlite3_step(sel_file) == SQLITE_ROW) {
          int64_t ms = sqlite3_column_int64(sel_file, 0);
          int64_t mn = sqlite3_column_int64(sel_file, 1);
          int64_t sz = sqlite3_column_int64(sel_file, 2);
          if (ms == (int64_t)elig[i].st.st_mtim.tv_sec && mn == (int64_t)elig[i].st.st_mtim.tv_nsec &&
              sz == (int64_t)elig[i].st.st_size) {
            hit = true;
          }
        }
        if (!hit) missed[n_missed++] = i;
      }

      bool tx_ok = missed != NULL;
      if (tx_ok && n_missed > 0) {
        if (sqlite3_exec(db, "BEGIN IMMEDIATE;", NULL, NULL, NULL) == SQLITE_OK) {
          for (size_t k = 0; k < n_missed; ++k) {
            const claude_file_t *cf = &elig[missed[k]];
            sqlite3_reset(del_turns);
            sqlite3_bind_text(del_turns, 1, cf->path, -1, SQLITE_STATIC);
            if (sqlite3_step(del_turns) != SQLITE_DONE) {
              tx_ok = false;
              break;
            }
            if (!claude_parse_file(cf->path, &cf->st, &line, &line_cap, ins_turn, NULL, 0.0, NULL)) {
              tx_ok = false;
              break;
            }
            sqlite3_reset(ups_file);
            sqlite3_bind_text(ups_file, 1, cf->path, -1, SQLITE_STATIC);
            sqlite3_bind_int64(ups_file, 2, (int64_t)cf->st.st_mtim.tv_sec);
            sqlite3_bind_int64(ups_file, 3, (int64_t)cf->st.st_mtim.tv_nsec);
            sqlite3_bind_int64(ups_file, 4, (int64_t)cf->st.st_size);
            if (sqlite3_step(ups_file) != SQLITE_DONE) {
              tx_ok = false;
              break;
            }
          }
          if (tx_ok && sqlite3_exec(db, "COMMIT;", NULL, NULL, NULL) != SQLITE_OK) tx_ok = false;
          if (!tx_ok) sqlite3_exec(db, "ROLLBACK;", NULL, NULL, NULL);
        } else {
          tx_ok = false;
        }
      }

      if (tx_ok) {
        const ai_provider_usage_t before = *pu; /* quotas only: no turn has been added yet */
        int rc = SQLITE_DONE;
        for (size_t i = 0; i < n_elig && rc == SQLITE_DONE; ++i) {
          sqlite3_reset(sel_turns);
          sqlite3_bind_text(sel_turns, 1, elig[i].path, -1, SQLITE_STATIC);
          sqlite3_bind_double(sel_turns, 2, cutoff_epoch);
          sqlite3_bind_double(sel_turns, 3, cutoff_epoch);
          while ((rc = sqlite3_step(sel_turns)) == SQLITE_ROW) {
            double ts = sqlite3_column_double(sel_turns, 0);
            const char *model = (const char *)sqlite3_column_text(sel_turns, 1);
            const char *sid = (const char *)sqlite3_column_text(sel_turns, 2);
            const char *cwd = (const char *)sqlite3_column_text(sel_turns, 3);
            int64_t inp = sqlite3_column_int64(sel_turns, 4);
            int64_t cache_r = sqlite3_column_int64(sel_turns, 5);
            int64_t cache_w = sqlite3_column_int64(sel_turns, 6);
            int64_t out_tok = sqlite3_column_int64(sel_turns, 7);
            int64_t reas = sqlite3_column_int64(sel_turns, 8);
            claude_apply_turn(
                pu,
                ts,
                model ? model : "claude",
                sid ? sid : "",
                cwd ? cwd : "",
                inp,
                cache_r,
                cache_w,
                out_tok,
                reas,
                &last_sidx
            );
          }
        }
        used_cache = rc == SQLITE_DONE;
        if (!used_cache) { /* drop the partial counts and parse the logs directly */
          free(pu->by_model);
          free(pu->by_day);
          free(pu->sessions);
          *pu = before;
          last_sidx = -1;
        }
      }
      free(missed);
    }

    sqlite3_finalize(sel_file);
    sqlite3_finalize(del_turns);
    sqlite3_finalize(ins_turn);
    sqlite3_finalize(ups_file);
    sqlite3_finalize(sel_turns);
    sqlite3_close(db);
  }

  if (!used_cache) {
    for (size_t i = 0; i < n_elig; ++i) {
      claude_parse_file(elig[i].path, &elig[i].st, &line, &line_cap, NULL, pu, cutoff_epoch, &last_sidx);
    }
  }

  free(elig);
  free(line);
  globfree(&g);
  pu->sessions_count = pu->n_sessions;
}

typedef struct {
  char *path;
  double mtime;
} file_mtime_t;

static void walk_jsonl_files(const char *dir_path, file_mtime_t **list, int *n, int *cap) {
  DIR *d = opendir(dir_path);
  if (!d) return;
  struct dirent *de;
  while ((de = readdir(d)) != NULL) {
    if (de->d_name[0] == '.') continue;
    char full[1024];
    snprintf(full, sizeof(full), "%s/%s", dir_path, de->d_name);
    struct stat st;
    if (stat(full, &st) != 0) continue;
    if (S_ISDIR(st.st_mode)) {
      walk_jsonl_files(full, list, n, cap);
    } else if (S_ISREG(st.st_mode)) {
      size_t len = strlen(de->d_name);
      if (len > 6 && strcmp(de->d_name + len - 6, ".jsonl") == 0) {
        if (*n >= *cap) {
          int ncap = *cap ? *cap * 2 : 64;
          file_mtime_t *nl = realloc(*list, (size_t)ncap * sizeof(file_mtime_t));
          if (!nl) continue;
          *list = nl;
          *cap = ncap;
        }
        (*list)[*n].path = strdup(full);
        (*list)[*n].mtime = (double)st.st_mtime;
        ++(*n);
      }
    }
  }
  closedir(d);
}

static int cmp_file_mtime(const void *a, const void *b) {
  const file_mtime_t *fa = (const file_mtime_t *)a;
  const file_mtime_t *fb = (const file_mtime_t *)b;
  if (fa->mtime < fb->mtime) return -1;
  if (fa->mtime > fb->mtime) return 1;
  return strcmp(fa->path, fb->path);
}

static void collect_codex(ai_provider_usage_t *pu, const char *base_dir, double cutoff_epoch) {
  snprintf(pu->provider, sizeof(pu->provider), "codex");
  struct stat st;
  if (stat(base_dir, &st) != 0 || !S_ISDIR(st.st_mode)) {
    snprintf(pu->quota_note, sizeof(pu->quota_note), "unavailable");
    return;
  }

  file_mtime_t *files = NULL;
  int n_files = 0, cap_files = 0;
  char sub[1024];
  snprintf(sub, sizeof(sub), "%s/sessions", base_dir);
  walk_jsonl_files(sub, &files, &n_files, &cap_files);
  snprintf(sub, sizeof(sub), "%s/archived_sessions", base_dir);
  walk_jsonl_files(sub, &files, &n_files, &cap_files);
  if (n_files > 1) qsort(files, (size_t)n_files, sizeof(file_mtime_t), cmp_file_mtime);

  bool has_rl = false;
  double latest_rl_ts = 0.0;
  char rl_plan[32] = "codex";
  ai_quota_window_t rl_q[2];
  int rl_nq = 0;

  char(*rollout_sids)[128] = NULL;
  int n_rsids = 0, cap_rsids = 0;

  char *line = NULL;
  size_t line_cap = 0;

  for (int i = 0; i < n_files; ++i) {
    bool need_for_turns = (cutoff_epoch <= 0.0) || (files[i].mtime >= cutoff_epoch);
    bool is_recent = (i >= n_files - 5);
    if (!need_for_turns && !is_recent) continue;

    FILE *f = fopen(files[i].path, "r");
    if (!f) continue;

    char sid[128] = "";
    const char *slash = strrchr(files[i].path, '/');
    snprintf(sid, sizeof(sid), "%s", slash ? slash + 1 : files[i].path);
    char *dot = strrchr(sid, '.');
    if (dot) *dot = '\0';

    char cwd[512] = "";
    char cur_model[128] = "codex";
    int64_t prev_totals[5] = {0, 0, 0, 0, 0};

    ssize_t llen;
    while ((llen = getline(&line, &line_cap, f)) > 0) {
      jspan_t root = {line, line + llen};
      char otype[32];
      if (!jobj_get_str(root, "type", otype, sizeof(otype))) continue;
      jspan_t payload;
      if (!jobj_find(root, "payload", &payload)) continue;

      char ts_str[64];
      double ts = files[i].mtime;
      if (jobj_get_str(root, "timestamp", ts_str, sizeof(ts_str))) {
        parse_iso_ts(ts_str, &ts);
      }

      if (strcmp(otype, "session_meta") == 0) {
        if (!jobj_get_str(payload, "session_id", sid, sizeof(sid))) {
          jobj_get_str(payload, "id", sid, sizeof(sid));
        }
        jobj_get_str(payload, "cwd", cwd, sizeof(cwd));
      } else if (strcmp(otype, "turn_context") == 0) {
        jobj_get_str(payload, "model", cur_model, sizeof(cur_model));
        jobj_get_str(payload, "cwd", cwd, sizeof(cwd));
      } else if (strcmp(otype, "event_msg") == 0) {
        char ptype[32];
        if (!jobj_get_str(payload, "type", ptype, sizeof(ptype)) || strcmp(ptype, "token_count") != 0) {
          continue;
        }
        jspan_t rl;
        if (jobj_find(payload, "rate_limits", &rl) && !jspan_is_null(rl) && ts >= latest_rl_ts) {
          char cur_plan[32] = "codex";
          if (!jobj_get_str(rl, "plan_type", cur_plan, sizeof(cur_plan)) || !*cur_plan) {
            snprintf(cur_plan, sizeof(cur_plan), "codex");
          }
          const char *keys[2] = {"primary", "secondary"};
          const char *labels[2] = {"5h", "7d"};
          const int def_wins[2] = {5 * 3600, 7 * 86400};
          ai_quota_window_t cur_q[2];
          int cur_nq = 0;
          for (int w = 0; w < 2; ++w) {
            jspan_t win;
            double upct = 0.0;
            if (jobj_find(rl, keys[w], &win) && !jspan_is_null(win) &&
                jobj_get_double(win, "used_percent", &upct)) {
              ai_quota_window_t *qw = &cur_q[cur_nq++];
              memset(qw, 0, sizeof(*qw));
              snprintf(qw->label, sizeof(qw->label), "%s", labels[w]);
              qw->used_pct = upct;
              int64_t wmin = jobj_get_i64(win, "window_minutes", def_wins[w] / 60);
              qw->window_seconds = (int)(wmin * 60);
              qw->has_reset = jobj_get_double(win, "resets_at", &qw->reset_epoch);
              qw->has_updated = true;
              qw->updated_epoch = ts;
            }
          }
          if (cur_nq > 0) {
            latest_rl_ts = ts;
            has_rl = true;
            rl_nq = cur_nq;
            snprintf(rl_plan, sizeof(rl_plan), "%s", cur_plan);
            for (int k = 0; k < cur_nq; ++k) rl_q[k] = cur_q[k];
          }
        }

        jspan_t info;
        if (!jobj_find(payload, "info", &info) || jspan_is_null(info)) continue;
        jspan_t tot_u, last_u;
        int64_t inp = 0, cache_r = 0, cache_w = 0, out = 0, reas = 0;
        if (jobj_find(info, "total_token_usage", &tot_u) && !jspan_is_null(tot_u)) {
          int64_t cur[5] = {
              jobj_get_i64(tot_u, "input_tokens", 0),
              jobj_get_i64(tot_u, "cached_input_tokens", 0),
              jobj_get_i64(tot_u, "cache_write_input_tokens", 0),
              jobj_get_i64(tot_u, "output_tokens", 0),
              jobj_get_i64(tot_u, "reasoning_output_tokens", 0),
          };
          if (memcmp(cur, prev_totals, sizeof(cur)) == 0) continue;
          inp = cur[0] > prev_totals[0] ? cur[0] - prev_totals[0] : 0;
          cache_r = cur[1] > prev_totals[1] ? cur[1] - prev_totals[1] : 0;
          cache_w = cur[2] > prev_totals[2] ? cur[2] - prev_totals[2] : 0;
          out = cur[3] > prev_totals[3] ? cur[3] - prev_totals[3] : 0;
          reas = cur[4] > prev_totals[4] ? cur[4] - prev_totals[4] : 0;
          memcpy(prev_totals, cur, sizeof(cur));
        } else if (jobj_find(info, "last_token_usage", &last_u) && !jspan_is_null(last_u)) {
          inp = jobj_get_i64(last_u, "input_tokens", 0);
          cache_r = jobj_get_i64(last_u, "cached_input_tokens", 0);
          cache_w = jobj_get_i64(last_u, "cache_write_input_tokens", 0);
          out = jobj_get_i64(last_u, "output_tokens", 0);
          reas = jobj_get_i64(last_u, "reasoning_output_tokens", 0);
        } else {
          continue;
        }

        bool seen_sid = false;
        for (int k = 0; k < n_rsids; ++k) {
          if (strcmp(rollout_sids[k], sid) == 0) {
            seen_sid = true;
            break;
          }
        }
        if (!seen_sid) {
          if (n_rsids >= cap_rsids) {
            int ncap = cap_rsids ? cap_rsids * 2 : 32;
            void *np = realloc(rollout_sids, (size_t)ncap * sizeof(*rollout_sids));
            if (np) {
              rollout_sids = np;
              cap_rsids = ncap;
            }
          }
          if (n_rsids < cap_rsids) {
            snprintf(rollout_sids[n_rsids++], 128, "%s", sid);
          }
        }

        if (cutoff_epoch > 0.0 && ts < cutoff_epoch) continue;
        /* Codex input_tokens includes cached_input_tokens; subtract to keep total exact. */
        int64_t non_cached_inp = inp > cache_r ? inp - cache_r : 0;
        reas = reas > 0 && out > 0 ? (reas < out ? reas : out) : 0;
        int64_t tok = record_turn(pu, ts, cur_model, non_cached_inp, cache_r, cache_w, out - reas, reas);

        ai_session_info_t *s = session_get_or_add(pu, sid);
        if (s) {
          if (s->turns == 0) {
            s->updated_epoch = ts;
            snprintf(s->cwd, sizeof(s->cwd), "%s", cwd);
            snprintf(s->model, sizeof(s->model), "%s", cur_model);
            s->turns = 1;
            s->total_tokens = tok;
          } else {
            s->turns += 1;
            s->total_tokens += tok;
            if (ts >= s->updated_epoch) {
              s->updated_epoch = ts;
              snprintf(s->model, sizeof(s->model), "%s", cur_model);
              if (*cwd) snprintf(s->cwd, sizeof(s->cwd), "%s", cwd);
            }
          }
        }
      }
    }
    fclose(f);
  }
  free(line);
  for (int i = 0; i < n_files; ++i) free(files[i].path);
  free(files);

  if (has_rl) {
    snprintf(pu->quota_note, sizeof(pu->quota_note), "plan=%s", rl_plan);
    for (int i = 0; i < rl_nq; ++i) pu->quotas[pu->n_quotas++] = rl_q[i];
  } else {
    snprintf(pu->quota_note, sizeof(pu->quota_note), "no rate_limits in rollouts");
  }

  char db_path[1024];
  snprintf(db_path, sizeof(db_path), "%s/state_5.sqlite", base_dir);
  if (stat(db_path, &st) == 0 && S_ISREG(st.st_mode)) {
    sqlite3 *db = open_sqlite_ro(db_path);
    if (db) {
      sqlite3_stmt *stmt = NULL;
      const char *sql = "SELECT id, updated_at, cwd, title, tokens_used, model FROM threads";
      if (sqlite3_prepare_v2(db, sql, -1, &stmt, NULL) == SQLITE_OK) {
        while (sqlite3_step(stmt) == SQLITE_ROW) {
          const char *tid = (const char *)sqlite3_column_text(stmt, 0);
          double upd = sqlite3_column_double(stmt, 1);
          const char *cwd = (const char *)sqlite3_column_text(stmt, 2);
          const char *title = (const char *)sqlite3_column_text(stmt, 3);
          int64_t tok_used = sqlite3_column_int64(stmt, 4);
          const char *model = (const char *)sqlite3_column_text(stmt, 5);
          if (!tid || !*tid) continue;
          if (upd > 1e11) upd /= 1000.0;

          ai_session_info_t *existing = NULL;
          for (int i = 0; i < pu->n_sessions; ++i) {
            if (strcmp(pu->sessions[i].session_id, tid) == 0) {
              existing = &pu->sessions[i];
              break;
            }
          }
          if (existing) {
            if (title && *title) snprintf(existing->title, sizeof(existing->title), "%s", title);
            if (model && *model && strcmp(existing->model, "codex") == 0) {
              snprintf(existing->model, sizeof(existing->model), "%s", model);
            }
            continue;
          }
          bool in_rollout = false;
          for (int k = 0; k < n_rsids; ++k) {
            if (strcmp(rollout_sids[k], tid) == 0) {
              in_rollout = true;
              break;
            }
          }
          if (in_rollout) continue;
          if (cutoff_epoch > 0.0 && upd < cutoff_epoch) continue;
          if (tok_used <= 0) continue;
          const char *mname = (model && *model) ? model : "codex";
          record_turn(pu, upd, mname, tok_used, 0, 0, 0, 0);
          ai_session_info_t *ns = session_get_or_add(pu, tid);
          if (ns) {
            ns->updated_epoch = upd;
            snprintf(ns->cwd, sizeof(ns->cwd), "%s", cwd ? cwd : "");
            snprintf(ns->model, sizeof(ns->model), "%s", mname);
            ns->turns = 1;
            ns->total_tokens = tok_used;
            snprintf(ns->title, sizeof(ns->title), "%s", title ? title : "");
          }
        }
        sqlite3_finalize(stmt);
      }
      sqlite3_close(db);
    }
  }
  free(rollout_sids);
  pu->sessions_count = pu->n_sessions;
}

static int cmp_session_desc(const void *a, const void *b) {
  const ai_session_info_t *sa = (const ai_session_info_t *)a;
  const ai_session_info_t *sb = (const ai_session_info_t *)b;
  if (sa->updated_epoch > sb->updated_epoch) return -1;
  if (sa->updated_epoch < sb->updated_epoch) return 1;
  return 0;
}

/* Antigravity quota: `agy -p /usage --output-format json` (about 3 s, no model turn). The reply is cached
 * like the Claude usage API so CLI and TUI share one call per AGY_USAGE_TTL seconds. */
#define AGY_USAGE_TTL 300 /* longer than the 4 min period of ai-usage-quota.timer */

static bool jarray_next(jspan_t array, const char **cursor, jspan_t *value) {
  const char *p = skip_ws(*cursor ? *cursor : array.p, array.end);
  char separator = *cursor ? ',' : '[';
  if (p >= array.end || *p != separator) return false;
  p = skip_ws(p + 1, array.end);
  if (p >= array.end || *p == ']') return false;
  const char *end = skip_value(p, array.end);
  if (end <= p || end >= array.end) return false;
  *value = (jspan_t){p, end};
  *cursor = end;
  return true;
}

typedef struct {
  pid_t pid;
  int fd;
  double deadline;
} agy_proc_t;

static double monotonic_now(void) {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (double)ts.tv_sec + (double)ts.tv_nsec * 1e-9;
}

static bool agy_spawn(agy_proc_t *proc) {
  proc->pid = -1;
  proc->fd = -1;
  proc->deadline = 0.0;
  int pfd[2];
  if (pipe2(pfd, O_CLOEXEC) != 0) return false;
  pid_t pid = fork();
  if (pid < 0) {
    close(pfd[0]);
    close(pfd[1]);
    return false;
  }
  if (pid == 0) {
    setpgid(0, 0);
    if (pfd[1] == STDOUT_FILENO) fcntl(pfd[1], F_SETFD, 0);
    else dup2(pfd[1], STDOUT_FILENO); /* the copy stays open in agy; the pipe itself is close-on-exec */
    int devnull = open("/dev/null", O_RDWR);
    if (devnull >= 0) {
      dup2(devnull, STDIN_FILENO);
      dup2(devnull, STDERR_FILENO);
      if (devnull > 2) close(devnull);
    }
    execlp(
        "sh",
        "sh",
        "-c",
        "PATH=\"$PATH:$HOME/.local/bin\" exec agy -p /usage --output-format json",
        (char *)NULL
    );
    _exit(127);
  }
  setpgid(pid, pid);
  close(pfd[1]);
  int fl = fcntl(pfd[0], F_GETFL, 0);
  if (fl >= 0) fcntl(pfd[0], F_SETFL, fl | O_NONBLOCK);
  proc->pid = pid;
  proc->fd = pfd[0];
  proc->deadline = monotonic_now() + 15.0;
  return true;
}

static void agy_kill_and_reap(pid_t pid) {
  kill(-pid, SIGTERM);
  int st = 0;
  double give_up = monotonic_now() + 0.15;
  while (monotonic_now() < give_up) {
    pid_t r = waitpid(pid, &st, WNOHANG);
    if (r == pid || (r < 0 && errno != EINTR)) return;
    struct timespec nap = {.tv_sec = 0, .tv_nsec = 10000000L};
    nanosleep(&nap, NULL);
  }
  kill(-pid, SIGKILL);
  while (waitpid(pid, &st, 0) < 0 && errno == EINTR) {}
}

static bool agy_wait(agy_proc_t *proc, strbuf_t *body, const volatile sig_atomic_t *cancel) {
  if (proc->pid <= 0 || proc->fd < 0) return false;
  bool aborted = false;
  char chunk[4096];
  for (;;) {
    if (cancelled(cancel) || monotonic_now() >= proc->deadline) {
      aborted = true;
      break;
    }
    struct pollfd pfd = {.fd = proc->fd, .events = POLLIN};
    int pr = poll(&pfd, 1, 50);
    if (pr < 0) {
      if (errno == EINTR) continue;
      aborted = true;
      break;
    }
    if (pr == 0) continue;
    ssize_t n = read(proc->fd, chunk, sizeof(chunk));
    if (n > 0) {
      sb_append(body, chunk, (size_t)n);
    } else if (n == 0) {
      break;
    } else if (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) {
      aborted = true;
      break;
    }
  }
  close(proc->fd);
  proc->fd = -1;
  /* agy can linger after closing its output, so this wait also obeys cancel and the deadline. */
  int st = 0;
  pid_t reaped = 0;
  while (!aborted && (reaped = waitpid(proc->pid, &st, WNOHANG)) != proc->pid) {
    if (reaped < 0 && errno != EINTR) break;
    aborted = cancelled(cancel) || monotonic_now() >= proc->deadline;
    struct timespec nap = {.tv_sec = 0, .tv_nsec = 10000000L};
    if (!aborted) nanosleep(&nap, NULL);
  }
  if (aborted) agy_kill_and_reap(proc->pid);
  bool exited = !aborted && reaped == proc->pid;
  proc->pid = -1;
  return exited && WIFEXITED(st) && WEXITSTATUS(st) == 0 && body->buf && strstr(body->buf, "\"groups\"") != NULL;
}

/* "Gemini Models" -> "Gemini", "Claude and GPT models" -> "Claude/GPT". */
static void agy_group_label(const char *name, char *out, size_t cap) {
  char tmp[64];
  size_t n = 0;
  for (const char *c = name; *c && n + 1 < sizeof(tmp);) {
    if (!strncmp(c, " and ", 5)) {
      tmp[n++] = '/';
      c += 5;
    } else tmp[n++] = *c++;
  }
  tmp[n] = '\0';
  if (n > 7 && !strcasecmp(tmp + n - 7, " models")) tmp[n - 7] = '\0';
  snprintf(out, cap, "%s", tmp);
}

static void agy_parse_quota(ai_provider_usage_t *pu, const char *json, double updated, bool stale) {
  jspan_t root = {json, json + strlen(json)}, command, data, groups, group;
  if (!jobj_find(root, "command", &command) || !jobj_find(command, "data", &data) ||
      !jobj_find(data, "groups", &groups))
    return;
  const char *gc = NULL;
  while (jarray_next(groups, &gc, &group)) {
    char name[64], label[16];
    jspan_t buckets, b;
    if (!jobj_get_str(group, "name", name, sizeof(name)) || !jobj_find(group, "buckets", &buckets)) continue;
    agy_group_label(name, label, sizeof(label));
    for (int weekly = 0; weekly < 2; ++weekly) { /* 5h row before 7d row within a group */
      const char *bc = NULL;
      while (pu->n_quotas < 4 && jarray_next(buckets, &bc, &b)) {
        char window[16], reset[64];
        double remaining;
        if (!jobj_get_str(b, "window", window, sizeof(window)) || strcmp(window, weekly ? "weekly" : "5h") ||
            !jobj_get_double(b, "remaining_fraction", &remaining) || !isfinite(remaining) || remaining < 0.0 ||
            remaining > 1.0)
          continue;
        ai_quota_window_t *q = &pu->quotas[pu->n_quotas++];
        memset(q, 0, sizeof(*q));
        snprintf(q->label, sizeof(q->label), "%s %.12s", weekly ? "7d" : "5h", label);
        q->window_seconds = weekly ? 7 * 86400 : 5 * 3600;
        q->used_pct = (1.0 - remaining) * 100.0;
        /* An untouched group reports reset_time 1970-01-01. */
        q->has_reset = jobj_get_str(b, "reset_time", reset, sizeof(reset)) && parse_iso_ts(reset, &q->reset_epoch) &&
                       q->reset_epoch > 0.0;
        q->has_updated = true;
        q->updated_epoch = updated;
        q->is_stale = stale;
      }
    }
  }
}

static void agy_quota(ai_provider_usage_t *pu) {
  char dir[1024], path[1100];
  cache_path("agy-usage.json", dir, path);
  struct stat st;
  char *buf = slurp(path, &st);
  if (buf) {
    bool stale = (time(NULL) - st.st_mtime) >= AGY_USAGE_TTL;
    agy_parse_quota(pu, buf, (double)st.st_mtime, stale);
  }
  free(buf);
  snprintf(pu->quota_note, sizeof(pu->quota_note), "%s", pu->n_quotas ? "agy /usage" : "unavailable");
}

typedef struct {
  char cid[128];
  char title[256];
  char cwd[512];
} agy_summary_t;

/* First folder of a list like ["file:///home/me/my%20code"], as a plain path. */
static void workspace_path(const char *uris, char *out, size_t cap) {
  jspan_t list = {uris, uris + strlen(uris)}, first;
  const char *cursor = NULL;
  char uri[512];
  snprintf(out, cap, "%s", uris);
  if (!jarray_next(list, &cursor, &first) || first.end - first.p < 2 || *first.p != '"') return;
  jspan_unquote(first, uri, sizeof(uri));
  const char *path = !strncmp(uri, "file://", 7) ? uri + 7 : uri;
  char *decoded = curl_easy_unescape(NULL, path, 0, NULL);
  snprintf(out, cap, "%s", decoded ? decoded : path);
  curl_free(decoded);
}

/* Titles and workspaces per conversation id from the CLI and IDE summary databases. */
static agy_summary_t *agy_summaries(const char *base_dir, int *n_out) {
  agy_summary_t *sums = NULL;
  int n = 0, cap = 0;
  const char *rels[] = {"antigravity-cli/conversation_summaries.db", "antigravity/conversation_summaries.db"};
  for (int d = 0; d < 2; ++d) {
    char db_path[1100];
    struct stat st;
    snprintf(db_path, sizeof(db_path), "%.1000s/%s", base_dir, rels[d]);
    if (stat(db_path, &st) != 0 || !S_ISREG(st.st_mode)) continue;
    sqlite3 *db = open_sqlite_ro(db_path);
    if (!db) continue;
    sqlite3_stmt *stmt = NULL;
    if (sqlite3_prepare_v2(
            db, "SELECT conversation_id, title, workspace_uris FROM conversation_summaries", -1, &stmt, NULL
        ) == SQLITE_OK) {
      while (sqlite3_step(stmt) == SQLITE_ROW) {
        const char *cid = (const char *)sqlite3_column_text(stmt, 0);
        const char *title = (const char *)sqlite3_column_text(stmt, 1);
        const char *ws = (const char *)sqlite3_column_text(stmt, 2);
        if (!cid || !*cid) continue;
        if (n >= cap) {
          int ncap = cap ? cap * 2 : 32;
          agy_summary_t *ns = realloc(sums, (size_t)ncap * sizeof(*ns));
          if (!ns) continue;
          sums = ns;
          cap = ncap;
        }
        snprintf(sums[n].cid, sizeof(sums[n].cid), "%s", cid);
        snprintf(sums[n].title, sizeof(sums[n].title), "%s", title ? title : "");
        workspace_path(ws ? ws : "", sums[n].cwd, sizeof(sums[n].cwd));
        ++n;
      }
      sqlite3_finalize(stmt);
    }
    sqlite3_close(db);
  }
  *n_out = n;
  return sums;
}

static void collect_antigravity(ai_provider_usage_t *pu, const char *base_dir, double cutoff_epoch) {
  snprintf(pu->provider, sizeof(pu->provider), "antigravity");
  agy_quota(pu);

  int n_sums = 0;
  agy_summary_t *sums = agy_summaries(base_dir, &n_sums);
  char pattern[1100];
  snprintf(
      pattern,
      sizeof(pattern),
      "%.1000s/{antigravity,antigravity-cli}/brain/*/.system_generated/logs/transcript.jsonl",
      base_dir
  );
  glob_t g;
  if (glob(pattern, GLOB_BRACE | GLOB_NOSORT, NULL, &g) != 0) {
    free(sums);
    return;
  }
  char *line = NULL;
  size_t line_cap = 0;
  for (size_t i = 0; i < g.gl_pathc; ++i) {
    const char *tpath = g.gl_pathv[i];
    struct stat st;
    if (stat(tpath, &st) != 0 || (cutoff_epoch > 0.0 && (double)st.st_mtime < cutoff_epoch)) continue;

    char cid[128] = "";
    const char *cs = strstr(tpath, "/brain/");
    if (cs) {
      cs += 7;
      const char *ce = strchr(cs, '/');
      if (ce) snprintf(cid, sizeof(cid), "%.*s", (int)(ce - cs), cs);
    }
    const char *title = "", *cwd = "";
    for (int k = 0; k < n_sums; ++k)
      if (!strcmp(sums[k].cid, cid)) {
        title = sums[k].title;
        cwd = sums[k].cwd;
      }

    FILE *f = fopen(tpath, "r");
    if (!f) continue;
    /* Newer transcripts carry "model" on each response; older ones only a "Model Selection ... to X." input. */
    char cur_model[128] = "agy-default";
    ssize_t llen;
    while ((llen = getline(&line, &line_cap, f)) > 0) {
      jspan_t root = {line, line + llen};
      char ltype[32];
      if (!jobj_get_str(root, "type", ltype, sizeof(ltype))) continue;
      if (!strcmp(ltype, "USER_INPUT") && strstr(line, "Model Selection")) {
        char content[4096];
        const char *to = jobj_get_str(root, "content", content, sizeof(content)) ? strstr(content, "Model Selection")
                                                                                   : NULL;
        if (to && (to = strstr(to, " to "))) {
          to += 4;
          size_t mlen = strcspn(to, ".\r\n");
          if (mlen > 0 && mlen < sizeof(cur_model)) snprintf(cur_model, sizeof(cur_model), "%.*s", (int)mlen, to);
        }
        continue;
      }
      if (strcmp(ltype, "PLANNER_RESPONSE")) continue;
      jobj_get_str(root, "model", cur_model, sizeof(cur_model));
      char ts_str[64];
      double ts = (double)st.st_mtime;
      if (jobj_get_str(root, "created_at", ts_str, sizeof(ts_str))) parse_iso_ts(ts_str, &ts);
      if (cutoff_epoch > 0.0 && ts < cutoff_epoch) continue;
      int64_t inp = jobj_get_i64(root, "input_tokens", 0);
      int64_t cache_r = jobj_get_i64(root, "cache_read_tokens", 0);
      int64_t out = jobj_get_i64(root, "output_tokens", 0);
      if (inp == 0 && cache_r == 0 && out == 0) continue;

      int64_t tok = record_turn(pu, ts, cur_model, inp, cache_r, 0, out, 0);
      ai_session_info_t *s = session_get_or_add(pu, cid);
      if (!s) continue;
      if (s->turns == 0) {
        snprintf(s->cwd, sizeof(s->cwd), "%s", cwd);
        snprintf(s->title, sizeof(s->title), "%s", title);
      }
      s->turns += 1;
      s->total_tokens += tok;
      if (ts >= s->updated_epoch) {
        s->updated_epoch = ts;
        snprintf(s->model, sizeof(s->model), "%s", cur_model);
      }
    }
    fclose(f);
  }
  free(line);
  globfree(&g);
  free(sums);
  pu->sessions_count = pu->n_sessions;
}

static int cmp_model_desc(const void *a, const void *b) {
  const ai_keyed_stats_t *ma = (const ai_keyed_stats_t *)a;
  const ai_keyed_stats_t *mb = (const ai_keyed_stats_t *)b;
  int64_t ta = ai_token_stats_total(&ma->stats);
  int64_t tb = ai_token_stats_total(&mb->stats);
  if (ta > tb) return -1;
  if (ta < tb) return 1;
  return strcmp(ma->key, mb->key);
}

static int cmp_day_desc(const void *a, const void *b) {
  const ai_keyed_stats_t *da = (const ai_keyed_stats_t *)a;
  const ai_keyed_stats_t *db = (const ai_keyed_stats_t *)b;
  return strcmp(db->key, da->key);
}

int ai_usage_refresh_quotas(
    int provider_mask,
    const char *claude_dir,
    bool force,
    const volatile sig_atomic_t *cancel,
    void (*on_update)(void *),
    void *user
) {
  if (cancelled(cancel)) return 0;
  const char *home = getenv("HOME");
  if (!home) home = "";
  char def_claude[512];
  snprintf(def_claude, sizeof(def_claude), "%s/.claude", home);
  const char *cdir = (claude_dir && *claude_dir) ? claude_dir : def_claude;

  static pthread_mutex_t retry_mu = PTHREAD_MUTEX_INITIALIZER;
  static time_t agy_last_try = 0, claude_last_try = 0;
  static char agy_last_path[1100] = "", claude_last_path[1100] = "";

  time_t now = time(NULL);
  struct stat st;
  int updated = 0;

  /* 1. Spawn agy /usage first so it runs concurrently with Claude's HTTPS request. */
  char agy_dir[1024], agy_path[1100];
  agy_proc_t agy_proc = {.pid = -1, .fd = -1, .deadline = 0.0};
  bool agy_started = false;
  if (provider_mask & AI_PROVIDER_ANTIGRAVITY) {
    cache_path("agy-usage.json", agy_dir, agy_path);
    bool fresh = !force && stat(agy_path, &st) == 0 && now - st.st_mtime < AGY_USAGE_TTL;
    bool should_try = false;
    if (!fresh) {
      pthread_mutex_lock(&retry_mu);
      if (force || strcmp(agy_last_path, agy_path) != 0 || now - agy_last_try >= AGY_USAGE_TTL) {
        agy_last_try = now;
        snprintf(agy_last_path, sizeof(agy_last_path), "%s", agy_path);
        should_try = true;
      }
      pthread_mutex_unlock(&retry_mu);
    }
    if (should_try && !cancelled(cancel)) agy_started = agy_spawn(&agy_proc);
  }

  /* 2. Fetch Claude OAuth usage API while agy is running. */
  if ((provider_mask & AI_PROVIDER_CLAUDE) && !cancelled(cancel)) {
    char cl_dir[1024], cl_path[1100], token[512];
    cache_path("claude-usage.json", cl_dir, cl_path);
    bool fresh = !force && stat(cl_path, &st) == 0 && now - st.st_mtime < CLAUDE_USAGE_TTL;
    if (!fresh && claude_read_oauth_token(cdir, token, sizeof(token))) {
      bool should_try = false;
      pthread_mutex_lock(&retry_mu);
      if (force || strcmp(claude_last_path, cl_path) != 0 || now - claude_last_try >= CLAUDE_USAGE_TTL) {
        claude_last_try = now;
        snprintf(claude_last_path, sizeof(claude_last_path), "%s", cl_path);
        should_try = true;
      }
      pthread_mutex_unlock(&retry_mu);
      if (should_try) {
        strbuf_t body;
        sb_init(&body, 4096);
        if (claude_api_fetch(token, &body, cancel) && cache_write(cl_dir, cl_path, &body)) {
          updated |= AI_PROVIDER_CLAUDE;
          if (on_update) on_update(user);
        }
        free(body.buf);
      }
    }
  }

  /* 3. Finish collecting and reaping agy /usage. */
  if (agy_started) {
    strbuf_t body;
    sb_init(&body, 4096);
    if (agy_wait(&agy_proc, &body, cancel) && cache_write(agy_dir, agy_path, &body)) {
      updated |= AI_PROVIDER_ANTIGRAVITY;
      if (on_update) on_update(user);
    }
    free(body.buf);
  }

  return updated;
}

void ai_usage_collect_ex(
    ai_usage_report_t *out,
    int days,
    int provider_mask,
    int flags,
    double now_override,
    const char *claude_dir,
    const char *codex_dir,
    const char *antigravity_dir
) {
  memset(out, 0, sizeof(*out));
  double cur_now = now_override > 0.0 ? now_override : (double)time(NULL);
  double cutoff = (days > 0) ? (cur_now - (double)days * 86400.0) : 0.0;
  out->generated_at = cur_now;
  out->days = days > 0 ? days : 0;

  const char *home = getenv("HOME");
  if (!home) home = "";
  char def_claude[512], def_codex[512], def_agy[512];
  snprintf(def_claude, sizeof(def_claude), "%s/.claude", home);
  snprintf(def_codex, sizeof(def_codex), "%s/.codex", home);
  snprintf(def_agy, sizeof(def_agy), "%s/.gemini", home);

  const char *eff_claude = (claude_dir && *claude_dir) ? claude_dir : def_claude;
  const char *eff_codex = (codex_dir && *codex_dir) ? codex_dir : def_codex;
  const char *eff_agy = (antigravity_dir && *antigravity_dir) ? antigravity_dir : def_agy;

  if (!(flags & AI_COLLECT_CACHE_ONLY)) {
    ai_usage_refresh_quotas(provider_mask, eff_claude, false, NULL, NULL, NULL);
  }

  if (provider_mask & AI_PROVIDER_CLAUDE) {
    collect_claude(&out->providers[out->n_providers++], eff_claude, cutoff);
  }
  if (provider_mask & AI_PROVIDER_CODEX) {
    collect_codex(&out->providers[out->n_providers++], eff_codex, cutoff);
  }
  if (provider_mask & AI_PROVIDER_ANTIGRAVITY) {
    collect_antigravity(&out->providers[out->n_providers++], eff_agy, cutoff);
  }

  for (int i = 0; i < out->n_providers; ++i) {
    ai_provider_usage_t *pu = &out->providers[i];
    if (pu->n_models > 1) {
      qsort(pu->by_model, (size_t)pu->n_models, sizeof(ai_keyed_stats_t), cmp_model_desc);
    }
    if (pu->n_days > 1) {
      qsort(pu->by_day, (size_t)pu->n_days, sizeof(ai_keyed_stats_t), cmp_day_desc);
    }
    if (pu->n_sessions > 1) {
      qsort(pu->sessions, (size_t)pu->n_sessions, sizeof(ai_session_info_t), cmp_session_desc);
    }
  }
}

void ai_usage_collect(
    ai_usage_report_t *out,
    int days,
    int provider_mask,
    double now_override,
    const char *claude_dir,
    const char *codex_dir,
    const char *antigravity_dir
) {
  ai_usage_collect_ex(
      out, days, provider_mask, AI_COLLECT_DEFAULT, now_override, claude_dir, codex_dir, antigravity_dir
  );
}

void ai_usage_report_free(ai_usage_report_t *r) {
  if (!r) return;
  for (int i = 0; i < r->n_providers; ++i) {
    free(r->providers[i].by_model);
    free(r->providers[i].by_day);
    free(r->providers[i].sessions);
  }
  memset(r, 0, sizeof(*r));
}

static void write_stats_json(strbuf_t *sb, const ai_token_stats_t *t) {
  sb_printf(
      sb,
      "{\"turns\":%lld,\"input_tokens\":%lld,\"cache_read_tokens\":%lld,"
      "\"cache_write_tokens\":%lld,\"output_tokens\":%lld,\"reasoning_tokens\":%lld}",
      (long long)t->turns,
      (long long)t->input_tokens,
      (long long)t->cache_read_tokens,
      (long long)t->cache_write_tokens,
      (long long)t->output_tokens,
      (long long)t->reasoning_tokens
  );
}

char *ai_usage_report_to_json(const ai_usage_report_t *r) {
  strbuf_t sb;
  sb_init(&sb, 16384);
  sb_printf(&sb, "{\"generated_at\":%.3f,\"days\":", r->generated_at);
  if (r->days > 0) sb_printf(&sb, "%d", r->days);
  else sb_puts(&sb, "null");
  sb_puts(&sb, ",\"providers\":[");

  for (int i = 0; i < r->n_providers; ++i) {
    const ai_provider_usage_t *pu = &r->providers[i];
    if (i > 0) sb_puts(&sb, ",");
    sb_puts(&sb, "{\"provider\":");
    sb_json_str(&sb, pu->provider);
    sb_puts(&sb, ",\"quotas\":[");
    for (int q = 0; q < pu->n_quotas; ++q) {
      const ai_quota_window_t *qw = &pu->quotas[q];
      if (q > 0) sb_puts(&sb, ",");
      sb_puts(&sb, "{\"label\":");
      sb_json_str(&sb, qw->label);
      sb_printf(
          &sb, ",\"used_pct\":%.4f,\"window_seconds\":%d,\"reset_epoch\":", qw->used_pct, qw->window_seconds
      );
      if (qw->has_reset) sb_printf(&sb, "%.3f", qw->reset_epoch);
      else sb_puts(&sb, "null");
      sb_puts(&sb, ",\"updated_epoch\":");
      if (qw->has_updated) sb_printf(&sb, "%.3f", qw->updated_epoch);
      else sb_puts(&sb, "null");
      sb_puts(&sb, "}");
    }
    sb_puts(&sb, "],\"quota_note\":");
    sb_json_str(&sb, pu->quota_note);
    sb_printf(&sb, ",\"sessions_count\":%d,\"totals\":", pu->sessions_count);
    write_stats_json(&sb, &pu->totals);

    sb_puts(&sb, ",\"by_model\":{");
    for (int m = 0; m < pu->n_models; ++m) {
      if (m > 0) sb_puts(&sb, ",");
      sb_json_str(&sb, pu->by_model[m].key);
      sb_puts(&sb, ":");
      write_stats_json(&sb, &pu->by_model[m].stats);
    }
    sb_puts(&sb, "},\"by_day\":{");
    for (int d = 0; d < pu->n_days; ++d) {
      if (d > 0) sb_puts(&sb, ",");
      sb_json_str(&sb, pu->by_day[d].key);
      sb_puts(&sb, ":");
      write_stats_json(&sb, &pu->by_day[d].stats);
    }
    sb_puts(&sb, "},\"recent_sessions\":[");
    int lim = pu->n_sessions < 15 ? pu->n_sessions : 15;
    for (int s = 0; s < lim; ++s) {
      const ai_session_info_t *si = &pu->sessions[s];
      if (s > 0) sb_puts(&sb, ",");
      sb_puts(&sb, "{\"provider\":");
      sb_json_str(&sb, si->provider);
      sb_puts(&sb, ",\"session_id\":");
      sb_json_str(&sb, si->session_id);
      sb_printf(&sb, ",\"updated_epoch\":%.3f,\"cwd\":", si->updated_epoch);
      sb_json_str(&sb, si->cwd);
      sb_puts(&sb, ",\"model\":");
      sb_json_str(&sb, si->model);
      sb_printf(
          &sb,
          ",\"turns\":%lld,\"total_tokens\":%lld,\"title\":",
          (long long)si->turns,
          (long long)si->total_tokens
      );
      sb_json_str(&sb, si->title);
      sb_puts(&sb, "}");
    }
    sb_puts(&sb, "]}");
  }
  sb_puts(&sb, "]}");
  return sb.buf;
}

char *ai_usage_collect_json(
    int days,
    int provider_mask,
    double now_override,
    const char *claude_dir,
    const char *codex_dir,
    const char *antigravity_dir
) {
  ai_usage_report_t rep;
  ai_usage_collect(&rep, days, provider_mask, now_override, claude_dir, codex_dir, antigravity_dir);
  char *json = ai_usage_report_to_json(&rep);
  ai_usage_report_free(&rep);
  return json;
}

void ai_usage_free_string(char *s) {
  free(s);
}
