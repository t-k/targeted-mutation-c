/* The mutants --candidate and --candidates-from select */
#define _POSIX_C_SOURCE 200809L
#ifdef __APPLE__
#define _DARWIN_C_SOURCE
#endif

#include "tmt_internal.h"

#include <ctype.h>
#include <errno.h>
#include <limits.h>
#include <stdlib.h>
#include <string.h>

#define ID_MAX (sizeof(((tmt_candidate *)0)->prefix) - 1)
#define REPORT_DEPTH_MAX 64

static int add_candidate(tmt_config *cfg, const char *prefix, size_t len) {
  if (cfg->candidate_count == cfg->candidate_cap) {
    size_t cap = cfg->candidate_cap ? cfg->candidate_cap * 2 : 64;
    tmt_candidate *grown = realloc(cfg->candidates, cap * sizeof(*grown));
    if (!grown) return -1;
    cfg->candidates = grown;
    cfg->candidate_cap = cap;
  }
  tmt_candidate *c = &cfg->candidates[cfg->candidate_count++];
  memset(c, 0, sizeof(*c));
  memcpy(c->prefix, prefix, len);
  cfg->candidates_selected = true;
  return 0;
}

int tmt_candidate_add(tmt_config *cfg, const char *prefix, char *err, size_t err_cap) {
  size_t len = strlen(prefix);
  if (!len || len > ID_MAX) {
    snprintf(err, err_cap, "--candidate takes an ID prefix of 1 to %zu characters (got %zu)", ID_MAX, len);
    return -1;
  }
  if (add_candidate(cfg, prefix, len) != 0) {
    snprintf(err, err_cap, "out of memory");
    return -1;
  }
  return 0;
}

void tmt_candidates_free(tmt_config *cfg) {
  free(cfg->candidates);
  cfg->candidates = NULL;
  cfg->candidate_count = cfg->candidate_cap = 0;
  cfg->candidates_selected = false;
}

static bool is_id_prefix(const char *s, size_t len) {
  if (!len || len > ID_MAX) return false;
  for (size_t i = 0; i < len; i++) {
    if (!((s[i] >= '0' && s[i] <= '9') || (s[i] >= 'a' && s[i] <= 'f'))) return false;
  }
  return true;
}

/* A pipe has no size to ask for, as `<(jq ...)` gives one */
static char *read_stream(const char *path, size_t *len) {
  FILE *fp = fopen(path, "rb");
  if (!fp) return NULL;
  tmt_strbuf sb;
  sb_init(&sb);
  char chunk[65536];
  size_t n;
  int rc = sb_append(&sb, "", 0);
  while (rc == 0 && (n = fread(chunk, 1, sizeof(chunk), fp)) > 0) rc = sb_append(&sb, chunk, n);
  int saved = rc != 0 ? ENOMEM : errno;
  bool failed = rc != 0 || ferror(fp);
  fclose(fp);
  if (failed) {
    sb_free(&sb);
    errno = saved;
    return NULL;
  }
  *len = sb.len;
  return sb.data;
}

/* ---- A report: one JSON object (--format json) or one a line (jsonl) ---- */

typedef struct report_reader_s {
  const char *p; /* NUL-terminated */
  tmt_config *cfg;
  size_t findings, selected;
  const char *why; /* a finding that cannot be taken, or no memory */
} report_reader;

static void skip_ws(report_reader *r) {
  while (*r->p == ' ' || *r->p == '\t' || *r->p == '\n' || *r->p == '\r') r->p++;
}

/* The text between the quotes as written; IDs and verdicts hold no escapes */
static bool read_string(report_reader *r, const char **text, size_t *len) {
  if (*r->p != '"') return false;
  const char *start = ++r->p;
  while (*r->p != '"') {
    if (!*r->p) return false;
    if (*r->p == '\\' && !*++r->p) return false;
    r->p++;
  }
  *text = start;
  *len = (size_t)(r->p++ - start);
  return true;
}

static bool text_is(const char *text, size_t len, const char *want) {
  return len == strlen(want) && memcmp(text, want, len) == 0;
}

/* A verdict that another suite would not change; whatever else there is was left open */
static bool is_settled(const char *verdict, size_t len) {
  return text_is(verdict, len, tmt_verdict_name(TMT_V_KILLED)) ||
         text_is(verdict, len, tmt_verdict_name(TMT_V_IGNORED)) ||
         text_is(verdict, len, tmt_verdict_name(TMT_V_NON_VIABLE));
}

static bool take_finding(report_reader *r, const char *id, size_t id_len, const char *verdict, size_t verdict_len) {
  r->findings++;
  if (!is_id_prefix(id, id_len)) {
    r->why = "has a finding whose id is not one of tmtc";
    return false;
  }
  if (is_settled(verdict, verdict_len)) return true;
  if (add_candidate(r->cfg, id, id_len) != 0) {
    r->why = "does not fit in memory";
    return false;
  }
  r->selected++;
  return true;
}

static bool read_value(report_reader *r, int depth) {
  skip_ws(r);
  const char *text;
  size_t len;
  if (*r->p == '"') return read_string(r, &text, &len);
  if (*r->p != '{' && *r->p != '[') {
    size_t n = strspn(r->p, "+-.0123456789abcdefghijklmnopqrstuvwxyzE");
    r->p += n;
    return n > 0;
  }
  if (depth >= REPORT_DEPTH_MAX) return false;
  const bool object = *r->p == '{';
  const char close = object ? '}' : ']';
  const char *id = NULL, *verdict = NULL;
  size_t id_len = 0, verdict_len = 0;
  r->p++;
  skip_ws(r);
  for (bool first = true; *r->p != close; first = false) {
    if (!first) {
      if (*r->p != ',') return false;
      r->p++;
      skip_ws(r);
    }
    if (object) {
      if (!read_string(r, &text, &len)) return false;
      skip_ws(r);
      if (*r->p != ':') return false;
      r->p++;
      skip_ws(r);
      const bool is_id = text_is(text, len, "id"), is_verdict = text_is(text, len, "verdict");
      if ((is_id || is_verdict) && *r->p == '"') {
        if (!read_string(r, is_id ? &id : &verdict, is_id ? &id_len : &verdict_len)) return false;
        skip_ws(r);
        continue;
      }
    }
    if (!read_value(r, depth + 1)) return false;
    skip_ws(r);
  }
  r->p++;
  return !id || !verdict || take_finding(r, id, id_len, verdict, verdict_len);
}

static int load_report(tmt_config *cfg, const char *path, const char *buf, char *err, size_t err_cap) {
  report_reader r = { .p = buf, .cfg = cfg };
  for (skip_ws(&r); *r.p; skip_ws(&r)) {
    if (*r.p == '{' && read_value(&r, 0)) continue;
    snprintf(err, err_cap, "--candidates-from: '%.300s' %s", path,
             r.why ? r.why : "is not a complete tmtc JSON or JSONL report");
    return -1;
  }
  if (!r.findings) {
    snprintf(err, err_cap, "--candidates-from: the report '%.300s' holds no findings", path);
    return -1;
  }
  cfg->candidates_selected = true; /* also when none is left: none, not all */
  if (!cfg->quiet) {
    fprintf(stderr, "[tmtc] --candidates-from: selected %zu of %zu mutants, all but the killed, ignored and "
                    "non-viable ones\n", r.selected, r.findings);
  }
  return 0;
}

static int load_lines(tmt_config *cfg, const char *path, const char *buf, char *err, size_t err_cap) {
  size_t lineno = 0, taken = 0;
  for (const char *line = buf; *line;) {
    lineno++;
    const char *next = line + strcspn(line, "\n");
    const char *end = next;
    if (*next) next++;
    while (line < end && isspace((unsigned char)*line)) line++;
    while (end > line && isspace((unsigned char)end[-1])) end--;
    if (line < end && *line != '#') {
      if (!is_id_prefix(line, (size_t)(end - line))) {
        snprintf(err, err_cap, "--candidates-from: %.300s:%zu: expected a mutant ID (or 1 to %zu of its first "
                               "characters, 0-9 and a-f)", path, lineno, ID_MAX);
        return -1;
      }
      if (add_candidate(cfg, line, (size_t)(end - line)) != 0) {
        snprintf(err, err_cap, "out of memory");
        return -1;
      }
      taken++;
    }
    line = next;
  }
  if (!taken) {
    /* Not "no mutant": a list that a failed command left empty would pass as a clean run */
    snprintf(err, err_cap, "--candidates-from: '%.300s' names no mutant", path);
    return -1;
  }
  return 0;
}

int tmt_candidates_load(tmt_config *cfg, const char *path, char *err, size_t err_cap) {
  size_t len = 0;
  char *buf = read_stream(path, &len);
  if (!buf) {
    snprintf(err, err_cap, "--candidates-from: cannot read '%.300s': %s", path, strerror(errno));
    return -1;
  }
  int rc = -1;
  if (strlen(buf) != len) {
    snprintf(err, err_cap, "--candidates-from: '%.300s' holds a NUL byte", path);
  } else if (buf[strspn(buf, " \t\r\n")] == '{') {
    rc = load_report(cfg, path, buf, err, err_cap);
  } else {
    rc = load_lines(cfg, path, buf, err, err_cap);
  }
  free(buf);
  return rc;
}

bool tmt_candidate_matches(const tmt_config *cfg, const char *id) {
  bool any = !cfg->candidates_selected;
  for (size_t i = 0; i < cfg->candidate_count; i++) {
    tmt_candidate *c = &cfg->candidates[i];
    if (strncmp(id, c->prefix, strlen(c->prefix)) != 0) continue;
    c->matched = true;
    any = true;
  }
  return any;
}

void tmt_candidates_warn_unmatched(const tmt_config *cfg) {
  size_t unmatched = 0;
  const char *first = NULL;
  for (size_t i = 0; i < cfg->candidate_count; i++) {
    if (cfg->candidates[i].matched) continue;
    if (!unmatched++) first = cfg->candidates[i].prefix;
  }
  if (!unmatched || cfg->quiet) return;
  char clean[64];
  tmt_sanitize_terminal(first, clean, sizeof(clean));
  fprintf(stderr,
          "targeted-mutation-c: warning: %zu of %zu candidates matched no mutant in this run (first: %s); give the "
          "targets, --lines and profile of the run that named them, and check that the source has not changed\n",
          unmatched, cfg->candidate_count, clean);
}

/* ---- Targets that send signals ---- */

const char *tmt_source_signal_call(const char *src) {
  static const char *const calls[] = { "kill", "killpg", "tgkill", "sigqueue", "pidfd_send_signal" };
  char before = 0, before2 = 0; /* the last two characters that are no space */
  for (const char *p = src; *p;) {
    if (p[0] == '/' && p[1] == '/') {
      p += strcspn(p, "\n");
    } else if (p[0] == '/' && p[1] == '*') {
      const char *end = strstr(p + 2, "*/");
      if (!end) return NULL;
      p = end + 2;
    } else if (*p == '"' || *p == '\'') {
      const char quote = *p++;
      while (*p && *p != quote && *p != '\n') p += p[0] == '\\' && p[1] ? 2 : 1;
      if (*p) p++;
      before2 = 0;
      before = quote;
    } else if (isalnum((unsigned char)*p) || *p == '_') {
      const char *word = p;
      while (isalnum((unsigned char)*p) || *p == '_') p++;
      const size_t len = (size_t)(p - word);
      const bool member = before == '.' || (before == '>' && before2 == '-');
      before2 = 0;
      before = p[-1];
      if (member || p[strspn(p, " \t\r\n")] != '(') continue;
      for (size_t i = 0; i < sizeof(calls) / sizeof(calls[0]); i++) {
        if (text_is(word, len, calls[i])) return calls[i];
      }
    } else {
      if (!isspace((unsigned char)*p)) {
        before2 = before;
        before = *p;
      }
      p++;
    }
  }
  return NULL;
}

void tmt_warn_signal_targets(const char *abs_proj, const tmt_mutant_list *mutants) {
  const char *last = "";
  for (size_t i = 0; i < mutants->count; i++) {
    const char *file = mutants->items[i].file;
    if (strcmp(file, last) == 0) continue;
    last = file;
    bool seen = false;
    for (size_t k = 0; k < i && !seen; k++) seen = strcmp(mutants->items[k].file, file) == 0;
    if (seen) continue;
    char path[PATH_MAX];
    int n = file[0] == '/' ? snprintf(path, sizeof(path), "%s", file)
                           : snprintf(path, sizeof(path), "%s/%s", abs_proj, file);
    if (n < 0 || (size_t)n >= sizeof(path)) continue;
    char *src = tmt_read_file(path, NULL);
    if (!src) continue;
    const char *call = tmt_source_signal_call(src);
    free(src);
    if (!call) continue;
    char clean[600];
    tmt_sanitize_terminal(file, clean, sizeof(clean));
    /* With --quiet too: such a mutant has ended a login session */
    fprintf(stderr,
            "targeted-mutation-c: warning: %s calls %s(): a mutant of it may signal processes outside the test, up to "
            "all of this user's; run analyze in a VM or container with its own PID namespace\n", clean, call);
  }
}
