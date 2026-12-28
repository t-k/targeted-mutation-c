/* String helpers fed with attacker-influenced text (source excerpts, paths, diagnostics, CLI typos) */
#define _POSIX_C_SOURCE 200809L
#define _XOPEN_SOURCE 700
#ifdef __APPLE__
#define _DARWIN_C_SOURCE
#endif

#include "tmt_internal.h"
#include "fuzz_common.h"

/* Plain backtracking reference for the glob matcher; gives up (returns -1) past a step budget */
static int ref_glob(const char *p, const char *t, long *budget) {
  if (--*budget < 0) return -1;
  while (*p) {
    if (p[0] == '*' && p[1] == '*') {
      while (*p == '*') p++;
      int dir = *p == '/'; /* a double star and a slash stand for whole directories */
      if (dir) p++;
      if (!*p) return 1;
      for (const char *s = t; ; s++) {
        int r = !dir || s == t || s[-1] == '/' ? ref_glob(p, s, budget) : 0;
        if (r != 0) return r;
        if (!*s) break;
      }
      return 0;
    } else if (*p == '*') {
      p++;
      for (const char *s = t; ; s++) {
        int r = ref_glob(p, s, budget);
        if (r != 0) return r;
        if (!*s || *s == '/') break;
      }
      return 0;
    } else if (*p == '?') {
      if (!*t || *t == '/') return 0;
      p++; t++;
    } else {
      if (*p != *t) return 0;
      p++; t++;
    }
  }
  return *t == '\0';
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
  char *all = fuzz_dup_cstr(data, size);
  /* Split at the first newline into (pattern, text) */
  char *text = strchr(all, '\n');
  if (text) *text++ = '\0'; else text = all + strlen(all);

  char clean[64];
  tmt_sanitize_terminal(all, clean, sizeof(clean));
  for (const unsigned char *p = (const unsigned char *)clean; *p; p++) {
    /* The sanitizer's contract: no control characters survive */
    if (*p < 0x20 || *p == 0x7f) abort();
  }
  char tiny[1];
  tmt_sanitize_terminal(all, tiny, sizeof(tiny));

  tmt_strbuf sb;
  sb_init(&sb);
  sb_append_json_escaped(&sb, all);
  sb_free(&sb);

  /* The memoized matcher must agree with plain backtracking wherever that terminates */
  bool matched = tmt_glob_match(all, text);
  long budget = 200000;
  int expected = ref_glob(all, text, &budget);
  if (expected >= 0 && (expected == 1) != matched) abort();
  (void)tmt_path_matches_pattern("/proj", all, text);
  (void)tmt_edit_distance(all, text);
  (void)tmt_rule_from_name(all);

  /* Clone exclusions: a normalized path is a fixed point, stays relative and inside the project,
     and excludes itself */
  char norm[TMT_CLONE_EXCLUDE_LEN], again[TMT_CLONE_EXCLUDE_LEN], why[512];
  int depth, next_depth;
  if (tmt_clone_include_normalize(all, norm, sizeof(norm), &depth, why, sizeof(why)) == 0) {
    if (depth < 1 || strncmp(norm, "../", 3) ||
        tmt_clone_include_normalize(norm, again, sizeof(again), &next_depth, why, sizeof(why)) ||
        depth != next_depth || strcmp(norm, again)) abort();
  }
  if (tmt_clone_exclude_normalize(all, norm, sizeof(norm), why, sizeof(why)) == 0) {
    if (!norm[0] || norm[0] == '/' || strlen(norm) >= sizeof(norm)) abort();
    if (tmt_clone_exclude_normalize(norm, again, sizeof(again), why, sizeof(why)) != 0 ||
        strcmp(norm, again) != 0) abort();
    for (const char *c = norm; *c; c = strchr(c, '/') ? strchr(c, '/') + 1 : c + strlen(c)) {
      if ((c[0] == '.' && (c[1] == '/' || c[1] == '\0')) ||
          (c[0] == '.' && c[1] == '.' && (c[2] == '/' || c[2] == '\0')) || c[0] == '/') abort();
    }
    char one[1][TMT_CLONE_EXCLUDE_LEN];
    memcpy(one[0], norm, strlen(norm) + 1);
    const char (*set)[TMT_CLONE_EXCLUDE_LEN] = (const char (*)[TMT_CLONE_EXCLUDE_LEN])one;
    if (tmt_clone_exclude_relation(norm, set, 1, false) != TMT_CLONE_SKIP) abort();
    (void)tmt_clone_exclude_relation(text, set, 1, true);
  }

  /* tmt:ignore directives: a spec stays within its buffer and free of the characters that end a
     scan-record field; covering every mutant implies covering any one of them */
  char spec[TMT_IGNORE_SPEC_LEN] = "";
  (void)tmt_ignore_spec_append(spec, sizeof(spec), all);
  (void)tmt_ignore_spec_append(spec, sizeof(spec), text);
  if (strlen(spec) >= sizeof(spec) || strpbrk(spec, "\t\n\r")) abort();
  char reason[128];
  uint32_t col = (uint32_t)size % 64;
  if (tmt_ignore_spec_covers_all(spec, col, reason)) {
    if (strlen(reason) >= sizeof(reason)) abort();
    if (!tmt_ignore_spec_match(spec, TMT_RULE_CMP_BOUNDARY, col, text, reason)) abort();
  }
  (void)tmt_ignore_spec_match(spec, (uint32_t)size % 20, col, all, reason);

  /* A file's directive map: lines in range, specs within their buffer */
  tmt_ignore_map map;
  if (tmt_ignore_map_build((const char *)data, size, &map) == 0) {
    for (size_t d = 0; d < map.ndir; d++) {
      if (map.dirs[d].first_line < 1 || map.dirs[d].first_line > map.dirs[d].last_line ||
          map.dirs[d].last_line > map.nlines) {
        abort();
      }
    }
    char site_spec[TMT_IGNORE_SPEC_LEN] = "";
    size_t s0 = size ? data[0] % (size + 1) : 0;
    tmt_ignore_map_apply(&map, s0, size, site_spec, sizeof(site_spec));
    if (strlen(site_spec) >= sizeof(site_spec)) abort();
    tmt_ignore_map_free(&map);
  }

  char id[32];
  tmt_compute_mutant_id(all, text, all, (uint32_t)size, text, all, id);
  free(all);
  return 0;
}
