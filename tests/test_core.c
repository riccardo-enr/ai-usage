#define _GNU_SOURCE
#include "ai_usage/core.h"

#include <dlfcn.h>
#include <fcntl.h>
#include <math.h>
#include <sqlite3.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

/* Replaces the C library's fclose: when armed, swaps a cache file right after it was read and closed. */
static const char *swap_from, *swap_to;
int fclose(FILE *f) {
  int (*real)(FILE *);
  void *symbol = dlsym(RTLD_NEXT, "fclose");
  memcpy(&real, &symbol, sizeof(real));
  int rc = real(f);
  if (swap_from) {
    if (rename(swap_from, swap_to) != 0) rc = EOF;
    swap_from = NULL;
  }
  return rc;
}

/* Replaces sqlite3_step to inject one database error, or one competing process, into the log cache code. */
static int fail_turn_row;             /* fail when this many cached turns have been read */
static const char *competing_dir;     /* another collection that runs right after the version check */
int sqlite3_step(sqlite3_stmt *stmt) {
  int (*real)(sqlite3_stmt *);
  void *symbol = dlsym(RTLD_NEXT, "sqlite3_step");
  memcpy(&real, &symbol, sizeof(real));
  const char *sql = sqlite3_sql(stmt);
  if (fail_turn_row && sql && !strncmp(sql, "SELECT ts, model", 16) && --fail_turn_row == 0) return SQLITE_IOERR;
  int rc = real(stmt);
  if (competing_dir && sql && !strcmp(sql, "PRAGMA user_version;")) {
    const char *dir = competing_dir;
    competing_dir = NULL;
    ai_usage_report_t other;
    ai_usage_collect_ex(&other, 0, AI_PROVIDER_CLAUDE, AI_COLLECT_CACHE_ONLY, 0.0, dir, dir, dir);
    ai_usage_report_free(&other);
  }
  return rc;
}

static double monotonic_seconds(void) {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (double)ts.tv_sec + (double)ts.tv_nsec * 1e-9;
}

#define CHECK(cond)                                                                                          \
  do {                                                                                                       \
    if (!(cond)) {                                                                                           \
      fprintf(stderr, "CHECK failed at %s:%d: %s\n", __FILE__, __LINE__, #cond);                             \
      return 1;                                                                                              \
    }                                                                                                        \
  } while (0)

static int write_text(const char *path, const char *content) {
  FILE *f = fopen(path, "w");
  if (!f) return -1;
  fputs(content, f);
  fclose(f);
  return 0;
}

int main(void) {
  double now = 1000000.0;
  ai_quota_window_t qw = {
      .label = "5h",
      .used_pct = 25.0,
      .window_seconds = 18000,
      .reset_epoch = now + 9000.0,
      .has_reset = true,
      .updated_epoch = now,
      .has_updated = true,
  };
  double el = 0.0, proj = 0.0;
  CHECK(ai_quota_elapsed_pct(&qw, now, &el) && fabs(el - 50.0) < 1e-6);
  CHECK(ai_quota_projected_pct(&qw, now, &proj) && fabs(proj - 50.0) < 1e-6);

  char tpl[] = "/tmp/ai-usage-test-XXXXXX";
  char *root = mkdtemp(tpl);
  CHECK(root != NULL);
  CHECK(setenv("XDG_RUNTIME_DIR", root, 1) == 0);

  const double now_override = 1794132000.0;
  char cmd[512];
  snprintf(cmd, sizeof(cmd), "mkdir -p '%s/claude/projects/demo' '%s/codex/sessions/2026/11/08'", root, root);
  CHECK(system(cmd) == 0);

  char pbuf[512];
  snprintf(pbuf, sizeof(pbuf), "%s/claude/usage-history.jsonl", root);
  CHECK(
      write_text(
          pbuf,
          "{\"t\":1794131913,\"pct\":12.0,\"reset\":1794146400,\"pct7\":34.0,\"reset7\":1794567600}\n"
          "{\"t\":1794131950,\"pct\":13.0,\"reset\":1794146400,\"pct7\":null,\"reset7\":null}\n"
      ) == 0
  );

  snprintf(pbuf, sizeof(pbuf), "%s/claude/projects/demo/sess1.jsonl", root);
  CHECK(
      write_text(
          pbuf,
          "{\"type\":\"assistant\",\"timestamp\":\"2026-11-08T10:00:00Z\",\"sessionId\":\"s-1\",\"cwd\":\"/"
          "tmp/demo\","
          "\"message\":{\"id\":\"msg_1\",\"model\":\"claude-opus-4-6\",\"usage\":{\"input_tokens\":100,"
          "\"cache_read_input_tokens\":400,\"cache_creation_input_tokens\":50,\"output_tokens\":80,"
          "\"output_tokens_details\":{\"thinking_tokens\":20}}}}\n"
      ) == 0
  );

  snprintf(pbuf, sizeof(pbuf), "%s/codex/sessions/2026/11/08/rollout-1.jsonl", root);
  CHECK(
      write_text(
          pbuf,
          "{\"timestamp\":\"2026-11-08T10:00:00Z\",\"type\":\"session_meta\",\"payload\":{\"session_id\":\"c-"
          "1\",\"cwd\":\"/tmp/codex\"}}\n"
          "{\"timestamp\":\"2026-11-08T10:00:01Z\",\"type\":\"turn_context\",\"payload\":{\"model\":\"gpt-6-"
          "astra\"}}\n"
          "{\"timestamp\":\"2026-11-08T10:00:05Z\",\"type\":\"event_msg\",\"payload\":{\"type\":\"token_"
          "count\","
          "\"info\":{\"total_token_usage\":{\"input_tokens\":1000,\"cached_input_tokens\":600,\"cache_write_"
          "input_tokens\":0,"
          "\"output_tokens\":200,\"reasoning_output_tokens\":50}},"
          "\"rate_limits\":{\"plan_type\":\"plus\",\"primary\":{\"used_percent\":15.0,\"window_minutes\":300,"
          "\"resets_at\":1794150000}}}}\n"
      ) == 0
  );

  /* Antigravity: one transcript plus a fresh cached `agy -p /usage` reply, so no agy process is spawned. */
  char gdir[256], cache[256];
  snprintf(gdir, sizeof(gdir), "%.200s/gemini", root);
  snprintf(cache, sizeof(cache), "%.200s/cache", root);
  snprintf(
      cmd, sizeof(cmd), "mkdir -p '%.200s/antigravity-cli/brain/g-1/.system_generated/logs' '%.200s/ai-usage'", gdir, cache
  );
  CHECK(system(cmd) == 0);
  CHECK(setenv("XDG_CACHE_HOME", cache, 1) == 0);
  snprintf(pbuf, sizeof(pbuf), "%s/antigravity-cli/brain/g-1/.system_generated/logs/transcript.jsonl", gdir);
  CHECK(
      write_text(
          pbuf,
          "{\"type\":\"USER_INPUT\",\"content\":\"hi\"}\n"
          "{\"type\":\"PLANNER_RESPONSE\",\"created_at\":\"2026-11-08T10:00:00Z\",\"model\":\"gemini-4-neon\","
          "\"input_tokens\":300,\"cache_read_tokens\":200,\"output_tokens\":50}\n"
      ) == 0
  );
  snprintf(pbuf, sizeof(pbuf), "%s/ai-usage/agy-usage.json", cache);
  CHECK(
      write_text(
          pbuf,
          "{\"status\":\"SUCCESS\",\"command\":{\"name\":\"usage\",\"data\":{\"groups\":["
          "{\"name\":\"Gemini Models\",\"buckets\":["
          "{\"window\":\"weekly\",\"remaining_fraction\":0.75,\"reset_time\":\"2026-12-06T15:01:04Z\"},"
          "{\"window\":\"5h\",\"remaining_fraction\":1,\"reset_time\":\"2026-11-30T10:32:56Z\"}]},"
          "{\"name\":\"Claude and GPT models\",\"buckets\":["
          "{\"window\":\"weekly\",\"remaining_fraction\":1,\"reset_time\":\"1970-01-01T00:00:00Z\"},"
          "{\"window\":\"5h\",\"remaining_fraction\":0.5,\"reset_time\":\"1970-01-01T00:00:00Z\"}]}]}}}"
      ) == 0
  );

  char cdir[512], xdir[512];
  snprintf(cdir, sizeof(cdir), "%s/claude", root);
  snprintf(xdir, sizeof(xdir), "%s/codex", root);

  ai_usage_report_t rep;
  ai_usage_collect(&rep, 0, AI_PROVIDER_ALL, now_override, cdir, xdir, gdir);
  CHECK(rep.n_providers == 3);
  const ai_provider_usage_t *agy = &rep.providers[2];
  CHECK(!strcmp(agy->provider, "antigravity") && agy->n_quotas == 4);
  CHECK(!strcmp(agy->quotas[0].label, "5h Gemini") && agy->quotas[0].used_pct == 0.0 && agy->quotas[0].has_reset);
  CHECK(!strcmp(agy->quotas[1].label, "7d Gemini") && agy->quotas[1].used_pct == 25.0);
  CHECK(!strcmp(agy->quotas[2].label, "5h Claude/GPT") && agy->quotas[2].used_pct == 50.0);
  CHECK(!agy->quotas[2].has_reset && !strcmp(agy->quotas[3].label, "7d Claude/GPT"));
  CHECK(ai_token_stats_total(&agy->totals) == 550 && agy->n_sessions == 1);
  CHECK(agy->n_models == 1 && !strcmp(agy->by_model[0].key, "gemini-4-neon"));
  CHECK(rep.providers[0].n_quotas == 2);
  CHECK(rep.providers[0].quotas[0].used_pct == 13.0);
  CHECK(rep.providers[0].quotas[1].used_pct == 34.0);
  CHECK(rep.providers[0].quotas[1].from_history);
  CHECK(rep.providers[0].totals.output_tokens == 60);
  CHECK(rep.providers[0].totals.reasoning_tokens == 20);
  CHECK(ai_token_stats_total(&rep.providers[0].totals) == 630);
  CHECK(rep.providers[1].totals.input_tokens == 400);
  CHECK(rep.providers[1].totals.cache_read_tokens == 600);
  CHECK(rep.providers[1].totals.output_tokens == 150);
  CHECK(rep.providers[1].totals.reasoning_tokens == 50);
  CHECK(ai_token_stats_total(&rep.providers[1].totals) == 1200);

  char *json = ai_usage_report_to_json(&rep);
  CHECK(json != NULL && strstr(json, "\"claude-opus-4-6\"") != NULL);
  ai_usage_free_string(json);
  ai_usage_report_free(&rep);

  /* Claude usage API: a fresh cached reply is parsed without touching the network. */
  char adir[256];
  snprintf(adir, sizeof(adir), "%.200s/api", root);
  snprintf(cmd, sizeof(cmd), "mkdir -p '%.200s'", adir);
  CHECK(system(cmd) == 0);
  snprintf(pbuf, sizeof(pbuf), "%s/.credentials.json", adir);
  CHECK(write_text(pbuf, "{\"claudeAiOauth\":{\"accessToken\":\"test\"}}") == 0);
  snprintf(pbuf, sizeof(pbuf), "%s/ai-usage/claude-usage.json", cache);
  CHECK(
      write_text(
          pbuf,
          "{\"five_hour\":{\"utilization\":17.0,\"resets_at\":\"2026-11-30T12:00:00+00:00\"},"
          "\"seven_day\":{\"utilization\":16.0,\"resets_at\":null},\"limits\":["
          "{\"kind\":\"weekly_scoped\",\"percent\":5,\"resets_at\":\"2026-12-04T11:00:00.030905+00:00\","
          "\"scope\":{\"model\":{\"id\":null,\"display_name\":\"Fable\"}}},"
          "{\"kind\":\"other\",\"percent\":9}]}"
      ) == 0
  );
  ai_usage_collect(&rep, 0, AI_PROVIDER_CLAUDE, now_override, adir, xdir, NULL);
  CHECK(rep.providers[0].n_quotas == 3);
  CHECK(rep.providers[0].quotas[0].used_pct == 17.0 && rep.providers[0].quotas[0].has_reset);
  CHECK(rep.providers[0].quotas[1].used_pct == 16.0 && !rep.providers[0].quotas[1].has_reset);
  CHECK(!strcmp(rep.providers[0].quotas[2].label, "7d Fable") && rep.providers[0].quotas[2].used_pct == 5.0);
  CHECK(rep.providers[0].quotas[2].has_reset);
  CHECK(!rep.providers[0].quotas[0].is_stale);
  ai_usage_report_free(&rep);

  /* Non-blocking cache-only speed test: expired caches + 10s sleeping stub agy must complete in < 200ms. */
  char bindir[256];
  snprintf(bindir, sizeof(bindir), "%.200s/bin", root);
  CHECK(mkdir(bindir, 0700) == 0);
  snprintf(pbuf, sizeof(pbuf), "%s/agy", bindir);
  CHECK(write_text(pbuf, "#!/bin/sh\nexec sleep 10\n") == 0);
  CHECK(chmod(pbuf, 0755) == 0);
  char *orig_path = getenv("PATH") ? strdup(getenv("PATH")) : NULL; /* setenv may invalidate getenv's result */
  char new_path[2048];
  snprintf(new_path, sizeof(new_path), "%s:%s", bindir, orig_path ? orig_path : "");
  CHECK(setenv("PATH", new_path, 1) == 0);

  struct timespec old_times[2] = {
      {.tv_sec = time(NULL) - 3600, .tv_nsec = 0},
      {.tv_sec = time(NULL) - 3600, .tv_nsec = 0},
  };
  snprintf(pbuf, sizeof(pbuf), "%s/ai-usage/agy-usage.json", cache);
  CHECK(utimensat(AT_FDCWD, pbuf, old_times, 0) == 0);
  snprintf(pbuf, sizeof(pbuf), "%s/ai-usage/claude-usage.json", cache);
  CHECK(utimensat(AT_FDCWD, pbuf, old_times, 0) == 0);

  double t0 = monotonic_seconds();
  ai_usage_collect_ex(&rep, 0, AI_PROVIDER_ALL, AI_COLLECT_CACHE_ONLY, now_override, adir, xdir, gdir);
  double cache_only_sec = monotonic_seconds() - t0;
  if (cache_only_sec > 0.20) {
    fprintf(stderr, "Cache-only collection too slow: %.3fs (limit 0.200s)\n", cache_only_sec);
    return 1;
  }
  CHECK(rep.n_providers == 3);
  CHECK(rep.providers[0].n_quotas == 3 && rep.providers[0].quotas[0].is_stale);
  CHECK(rep.providers[2].n_quotas == 4 && rep.providers[2].quotas[0].is_stale);
  ai_usage_report_free(&rep);
  if (orig_path) CHECK(setenv("PATH", orig_path, 1) == 0);
  free(orig_path);

  /* Antigravity stores the workspace as a JSON list of file URIs; the session shows a plain path. */
  sqlite3 *summaries = NULL;
  snprintf(pbuf, sizeof(pbuf), "%s/antigravity-cli/conversation_summaries.db", gdir);
  CHECK(sqlite3_open(pbuf, &summaries) == SQLITE_OK);
  CHECK(sqlite3_exec(
            summaries,
            "CREATE TABLE conversation_summaries(conversation_id TEXT, title TEXT, workspace_uris TEXT);"
            "INSERT INTO conversation_summaries VALUES('g-1', '', '[\"file:///work/my%20app\",\"file:///other\"]');",
            NULL,
            NULL,
            NULL
        ) == SQLITE_OK);
  sqlite3_close(summaries);
  ai_usage_collect_ex(&rep, 0, AI_PROVIDER_ANTIGRAVITY, AI_COLLECT_CACHE_ONLY, now_override, adir, xdir, gdir);
  CHECK(rep.providers[0].n_sessions == 1 && !strcmp(rep.providers[0].sessions[0].cwd, "/work/my app"));
  ai_usage_report_free(&rep);

  /* A cache replaced while it is read: the old quota must keep its old age. */
  char fresh_path[600];
  snprintf(fresh_path, sizeof(fresh_path), "%s/fresh.json", root);
  CHECK(write_text(fresh_path, "{}") == 0);
  snprintf(pbuf, sizeof(pbuf), "%s/ai-usage/agy-usage.json", cache);
  swap_to = pbuf;
  swap_from = fresh_path;
  ai_usage_collect_ex(&rep, 0, AI_PROVIDER_ANTIGRAVITY, AI_COLLECT_CACHE_ONLY, now_override, adir, xdir, gdir);
  CHECK(!swap_from && access(fresh_path, F_OK) != 0);
  CHECK(rep.providers[0].n_quotas == 4 && rep.providers[0].quotas[0].is_stale);
  ai_usage_report_free(&rep);

  /* Claude SQLite log cache correctness, cutoff filtering, invalidation, and warm speed (< 50ms on ~8MB). */
  char bigdir[256];
  snprintf(bigdir, sizeof(bigdir), "%.200s/bigclaude", root);
  snprintf(cmd, sizeof(cmd), "mkdir -p '%.200s/projects/big'", bigdir);
  CHECK(system(cmd) == 0);
  snprintf(pbuf, sizeof(pbuf), "%s/projects/big/sess.jsonl", bigdir);
  FILE *bf = fopen(pbuf, "w");
  CHECK(bf != NULL);
  char filler[1025];
  memset(filler, 'x', 1024);
  filler[1024] = '\0';
  for (int i = 0; i < 8000; ++i) {
    fprintf(bf, "{\"type\":\"user\",\"content\":\"%s\"}\n", filler);
    if (i < 100) {
      fprintf(
          bf,
          "{\"type\":\"assistant\",\"timestamp\":\"2026-11-01T10:00:00Z\",\"sessionId\":\"big-s\","
          "\"cwd\":\"/tmp/big\",\"message\":{\"id\":\"m_old_%d\",\"model\":\"claude-opus-4-6\","
          "\"usage\":{\"input_tokens\":10,\"cache_read_input_tokens\":20,\"output_tokens\":5}}}\n",
          i
      );
    } else if (i < 200) {
      fprintf(
          bf,
          "{\"type\":\"assistant\",\"timestamp\":\"2026-11-08T09:00:00Z\",\"sessionId\":\"big-s\","
          "\"cwd\":\"/tmp/big\",\"message\":{\"id\":\"m_new_%d\",\"model\":\"claude-opus-4-6\","
          "\"usage\":{\"input_tokens\":10,\"cache_read_input_tokens\":20,\"output_tokens\":5}}}\n",
          i
      );
    }
  }
  CHECK(fclose(bf) == 0);

  /* First pass warms log-cache.sqlite. */
  ai_usage_collect_ex(&rep, 0, AI_PROVIDER_CLAUDE, AI_COLLECT_CACHE_ONLY, now_override, bigdir, xdir, gdir);
  CHECK(rep.providers[0].totals.turns == 200);
  CHECK(ai_token_stats_total(&rep.providers[0].totals) == 200 * 35);
  ai_usage_report_free(&rep);

  /* Second pass must hit SQLite cache and complete in < 50ms. */
  t0 = monotonic_seconds();
  ai_usage_collect_ex(&rep, 0, AI_PROVIDER_CLAUDE, AI_COLLECT_CACHE_ONLY, now_override, bigdir, xdir, gdir);
  double warm_sec = monotonic_seconds() - t0;
  if (warm_sec > 0.05) {
    fprintf(stderr, "Warm cached Claude log scan too slow: %.3fs (limit 0.050s)\n", warm_sec);
    return 1;
  }
  CHECK(rep.providers[0].totals.turns == 200);
  CHECK(ai_token_stats_total(&rep.providers[0].totals) == 200 * 35);
  ai_usage_report_free(&rep);

  /* Cutoff filtering against cached multi-day turns (3 days before 2026-11-08 -> only 100 recent turns). */
  ai_usage_collect_ex(&rep, 3, AI_PROVIDER_CLAUDE, AI_COLLECT_CACHE_ONLY, now_override, bigdir, xdir, gdir);
  CHECK(rep.providers[0].totals.turns == 100);
  CHECK(ai_token_stats_total(&rep.providers[0].totals) == 100 * 35);
  ai_usage_report_free(&rep);

  /* Append a new turn -> cache must invalidate via size/mtime change and pick up 201 turns. */
  bf = fopen(pbuf, "a");
  CHECK(bf != NULL);
  fprintf(
      bf,
      "{\"type\":\"assistant\",\"timestamp\":\"2026-11-08T09:30:00Z\",\"sessionId\":\"big-s\","
      "\"cwd\":\"/tmp/big\",\"message\":{\"id\":\"m_extra\",\"model\":\"claude-opus-4-6\","
      "\"usage\":{\"input_tokens\":100,\"cache_read_input_tokens\":0,\"output_tokens\":50}}}\n"
  );
  CHECK(fclose(bf) == 0);
  ai_usage_collect_ex(&rep, 0, AI_PROVIDER_CLAUDE, AI_COLLECT_CACHE_ONLY, now_override, bigdir, xdir, gdir);
  CHECK(rep.providers[0].totals.turns == 201);
  CHECK(ai_token_stats_total(&rep.providers[0].totals) == 200 * 35 + 150);
  ai_usage_report_free(&rep);

  /* A database error halfway through the cached turns: the logs are parsed directly, nothing is lost or doubled. */
  fail_turn_row = 100;
  ai_usage_collect_ex(&rep, 0, AI_PROVIDER_CLAUDE, AI_COLLECT_CACHE_ONLY, now_override, bigdir, xdir, gdir);
  CHECK(fail_turn_row == 0);
  CHECK(rep.providers[0].totals.turns == 201 && rep.providers[0].n_sessions == 1);
  CHECK(ai_token_stats_total(&rep.providers[0].totals) == 200 * 35 + 150);
  ai_usage_report_free(&rep);

  /* Another process creates and fills a new log cache at the same time: its rows must survive. */
  snprintf(cmd, sizeof(cmd), "rm -f '%s/ai-usage/log-cache.sqlite'*", cache);
  CHECK(system(cmd) == 0);
  competing_dir = bigdir;
  ai_usage_collect_ex(&rep, 0, AI_PROVIDER_CLAUDE, AI_COLLECT_CACHE_ONLY, now_override, cdir, xdir, gdir);
  CHECK(!competing_dir);
  ai_usage_report_free(&rep);
  sqlite3 *log_db = NULL;
  sqlite3_stmt *rows = NULL;
  snprintf(pbuf, sizeof(pbuf), "%s/ai-usage/log-cache.sqlite", cache);
  CHECK(sqlite3_open(pbuf, &log_db) == SQLITE_OK);
  CHECK(sqlite3_prepare_v2(
            log_db, "SELECT COUNT(*) FROM claude_turns WHERE path LIKE '%/bigclaude/%'", -1, &rows, NULL
        ) == SQLITE_OK);
  CHECK(sqlite3_step(rows) == SQLITE_ROW && sqlite3_column_int(rows, 0) == 201);
  sqlite3_finalize(rows);
  sqlite3_close(log_db);

  snprintf(cmd, sizeof(cmd), "rm -rf '%s'", root);
  CHECK(system(cmd) == 0);
  printf(
      "All C unit tests passed (cache-only: %.1fms, warm 8MB log cache: %.1fms).\n",
      cache_only_sec * 1000.0,
      warm_sec * 1000.0
  );
  return 0;
}
