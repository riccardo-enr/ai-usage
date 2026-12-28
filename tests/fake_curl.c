/* LD_PRELOAD shim: answers every request with the file $FAKE_CLAUDE_REPLY and status 200, so tests need no network. */
#define _GNU_SOURCE
#include <curl/curl.h>
#include <dlfcn.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#undef curl_easy_getinfo

CURLcode curl_easy_perform(CURL *curl) {
  const char *reply = getenv("FAKE_CLAUDE_REPLY");
  CURLcode (*real)(CURL *);
  void *symbol = dlsym(RTLD_NEXT, "curl_easy_perform");
  memcpy(&real, &symbol, sizeof(real));
  if (!reply || !real) return CURLE_FAILED_INIT;
  char url[1024];
  snprintf(url, sizeof(url), "file://%s", reply);
  curl_easy_setopt(curl, CURLOPT_URL, url);
  return real(curl);
}

CURLcode curl_easy_getinfo(CURL *curl, CURLINFO info, ...) {
  (void)curl;
  if (info != CURLINFO_RESPONSE_CODE) return CURLE_UNKNOWN_OPTION;
  va_list args;
  va_start(args, info);
  *va_arg(args, long *) = 200;
  va_end(args);
  return CURLE_OK;
}
