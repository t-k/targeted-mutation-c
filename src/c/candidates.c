/* The mutants --candidate and --candidates-from select */
#define _POSIX_C_SOURCE 200809L
#ifdef __APPLE__
#define _DARWIN_C_SOURCE
#endif

#include "tmt_internal.h"
#include "tmt_gate_policy.h"

#include <ctype.h>
#include <errno.h>
#include <inttypes.h>
#include <limits.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#define ID_MAX (sizeof(((tmt_candidate *)0)->prefix) - 1)
#define REPORT_DEPTH_MAX 64
/* How the detail of a mutant starts that is ignored because its file sends signals */
#define SIGNAL_DETAIL "signal code: "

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
  cfg->candidates[cfg->candidate_count - 1].direct = true;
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
  char *exact = realloc(sb.data, sb.len + 1); /* a list may be large, and a read past it shows under ASan */
  return exact ? exact : sb.data;
}

/* ---- A report: one JSON object (--format json), or a summary and findings on lines of their own
   (jsonl; a finding may span lines, as jq prints them) ---- */

static int compare_prior_id(const void *a, const void *b) {
  tmt_mutant *const *left = a, *const *right = b;
  return strcmp((*left)->id, (*right)->id);
}

typedef struct report_reader_s {
  const char *p; /* NUL-terminated */
  tmt_config *cfg;
  tmt_mutant_list *prior_targets;
  tmt_mutant **by_id;
  size_t findings, selected;
  size_t held;     /* findings ignored as code that sends signals, and not selected */
  const char *end; /* of the last object at the root */
  bool summary;    /* the object at the root is a jsonl summary */
  bool has_total;  /* the summary says how many findings follow */
  unsigned long long total;
  bool whole;      /* an object with a findings array was read: nothing may follow it */
  const char *why; /* what is wrong with a finding; NULL: the text is no JSON */
} report_reader;

typedef struct json_text_s {
  const char *at; /* between the quotes, as written; NULL: no string was there */
  size_t len;
} json_text;

/* What a value is in the report. Only a finding may select a mutant: scan diagnostics and fields a
   later version adds are read past, whatever they hold */
typedef enum { PLACE_ROOT, PLACE_SUMMARY, PLACE_FINDINGS, PLACE_FINDING, PLACE_OTHER } report_place;

static void skip_ws(report_reader *r) {
  r->p += strspn(r->p, " \t\r\n");
}

/* Past the character when it stands here; never past the end */
static bool take_char(report_reader *r, char c) {
  if (*r->p != c) return false;
  r->p++;
  return true;
}

static bool text_is(json_text text, const char *want) {
  return text.at && text.len == strlen(want) && memcmp(text.at, want, text.len) == 0;
}

static bool read_string(report_reader *r, json_text *text) {
  if (*r->p != '"') return false;
  text->at = ++r->p;
  for (; *r->p != '"'; r->p++) {
    if ((unsigned char)*r->p < 0x20) return false; /* the end of the text too */
    if (*r->p != '\\') continue;
    r->p++;
    if (*r->p == 'u') {
      for (int i = 0; i < 4; i++) {
        if (!isxdigit((unsigned char)*++r->p)) return false;
      }
    } else if (!*r->p || !strchr("\"\\/bfnrt", *r->p)) {
      return false;
    }
  }
  text->len = (size_t)(r->p++ - text->at);
  return true;
}

static bool read_digits(report_reader *r) {
  size_t n = strspn(r->p, "0123456789");
  r->p += n;
  return n > 0;
}

/* A number, true, false or null */
static bool read_scalar(report_reader *r) {
  static const char *const words[] = { "true", "false", "null" };
  for (size_t i = 0; i < sizeof(words) / sizeof(words[0]); i++) {
    if (strncmp(r->p, words[i], strlen(words[i])) != 0) continue;
    r->p += strlen(words[i]);
    return true;
  }
  if (*r->p == '-') r->p++;
  if (!take_char(r, '0') && !read_digits(r)) return false; /* no 01: the 1 is left over */
  if (*r->p == '.') {
    r->p++;
    if (!read_digits(r)) return false;
  }
  if (*r->p == 'e' || *r->p == 'E') {
    r->p++;
    if (*r->p == '+' || *r->p == '-') r->p++;
    if (!read_digits(r)) return false;
  }
  return true;
}

static uint32_t verdict_of(json_text name) {
  /* list emits "unknown" for candidates it has not run. */
  if (text_is(name, "unknown")) return TMT_V_UNEVALUATED;
  for (uint32_t v = TMT_V_KILLED; v <= TMT_V_UNEVALUATED; v++) {
    if (text_is(name, tmt_verdict_name(v))) return v;
  }
  return 0;
}

static bool take_finding(report_reader *r, json_text id, json_text verdict_name, json_text detail) {
  r->findings++;
  const uint32_t verdict = verdict_of(verdict_name);
  if (!id.at || id.len != ID_MAX || !is_id_prefix(id.at, id.len) || !verdict) {
    r->why = "has a finding without an ID and a verdict of tmtc";
    return false;
  }
  /* Another suite changes none of these; whatever else there is was left open. What was ignored only
     because it sends signals is open to a run that may judge it */
  const size_t held = strlen(SIGNAL_DETAIL);
  const bool signal_code = verdict == TMT_V_IGNORED && detail.at && detail.len >= held &&
                           memcmp(detail.at, SIGNAL_DETAIL, held) == 0;
  if (signal_code && !r->cfg->allow_signal_code) r->held++;
  if (verdict == TMT_V_KILLED || verdict == TMT_V_NON_VIABLE) return true;
  if (verdict == TMT_V_IGNORED && !(signal_code && r->cfg->allow_signal_code)) return true;
  if (add_candidate(r->cfg, id.at, id.len) != 0) {
    r->why = "does not fit in memory";
    return false;
  }
  r->selected++;
  return true;
}

static bool read_value(report_reader *r, report_place place, int depth);

static bool read_array(report_reader *r, report_place place, int depth) {
  r->p++;
  skip_ws(r);
  for (bool first = true; *r->p != ']'; first = false) {
    if (!first && !take_char(r, ',')) return false;
    if (!read_value(r, place == PLACE_FINDINGS ? PLACE_FINDING : PLACE_OTHER, depth + 1)) return false;
  }
  r->p++;
  return true;
}

static bool read_object(report_reader *r, report_place place, int depth) {
  static const char *const fields[] = {"source_sha256", "file", "rule", "original", "replacement",
                                       "line", "col", "rule_id", "mut_op_or_mode", "param_u64", "evidence"};
  enum { FIELD_COUNT = sizeof(fields) / sizeof(fields[0]) };
  json_text values[FIELD_COUNT] = {0};
  json_text evaluation = {0}, id = {0}, verdict = {0}, type = {0}, detail = {0};
  bool has_id = false, has_verdict = false, has_type = false, has_findings = false, has_total = false;
  unsigned long long total = 0;
  r->p++;
  skip_ws(r);
  for (bool first = true; *r->p != '}'; first = false) {
    json_text key;
    if (!first && !take_char(r, ',')) return false;
    skip_ws(r);
    if (!read_string(r, &key)) return false;
    if (place != PLACE_OTHER && memchr(key.at, '\\', key.len)) return false; /* tmtc escapes none; it could hide an id */
    skip_ws(r);
    if (!take_char(r, ':')) return false;
    skip_ws(r);
    const bool is_id = text_is(key, "id"), is_verdict = text_is(key, "verdict");
    const bool is_findings = place == PLACE_ROOT && text_is(key, "findings");
    if (place != PLACE_OTHER && ((is_id && has_id) || (is_verdict && has_verdict) || (is_findings && has_findings))) {
      r->why = "gives an id, a verdict or its findings twice";
      return false;
    }
    if (r->prior_targets && place == PLACE_ROOT && text_is(key, "summary")) {
      if (r->summary || *r->p != '{' || !read_value(r, PLACE_SUMMARY, depth + 1)) return false;
      r->summary = true;
      continue;
    }
    if (place == PLACE_SUMMARY && text_is(key, "mutants_total")) {
      if (r->has_total || !isdigit((unsigned char)*r->p)) return false;
      char *end;
      r->total = strtoull(r->p, &end, 10);
      if (!read_scalar(r) || end != r->p) return false;
      skip_ws(r);
      r->has_total = true;
      continue;
    }
    if (r->prior_targets && place == PLACE_ROOT && text_is(key, "evaluation")) {
      if (evaluation.at || !read_string(r, &evaluation) || !text_is(evaluation, "complete")) return false;
      skip_ws(r);
      continue;
    }
    const bool is_type = place == PLACE_ROOT && text_is(key, "type");
    if (is_type && has_type) return false;
    has_type |= is_type;
    has_id |= is_id;
    has_verdict |= is_verdict;
    has_findings |= is_findings;
    if (is_findings && *r->p != '[') return false;
    /* A number read twice, or no whole number, matches no count of findings */
    if (place == PLACE_ROOT && text_is(key, "mutants_total")) {
      char *end;
      total = has_total || !isdigit((unsigned char)*r->p) ? ULLONG_MAX : strtoull(r->p, &end, 10);
      has_total = true;
    }
    if (r->prior_targets && place == PLACE_FINDING) {
      int k = 0;
      while (k < FIELD_COUNT && !text_is(key, fields[k])) k++;
      if (k < FIELD_COUNT) {
        if (values[k].at) return false;
        const char *start = r->p;
        if (!read_value(r, PLACE_OTHER, depth + 1)) return false;
        const char *end = r->p;
        while (end > start && isspace((unsigned char)end[-1])) end--;
        values[k] = (json_text){start, (size_t)(end - start)};
        continue;
      }
    }
    json_text *into = is_id ? &id : is_verdict ? &verdict : is_type ? &type : text_is(key, "detail") ? &detail : NULL;
    if (into && *r->p == '"') {
      if (!read_string(r, into)) return false;
      skip_ws(r);
    } else if (!read_value(r, is_findings ? PLACE_FINDINGS : PLACE_OTHER, depth + 1)) {
      return false;
    }
  }
  r->p++;
  if (has_findings && (has_id || has_verdict)) {
    r->why = "mixes a report and a finding";
    return false;
  }
  if (place == PLACE_ROOT) r->end = r->p;
  if (r->prior_targets && place == PLACE_ROOT && !evaluation.at) return false;
  if (has_findings) r->whole = true;
  if (place == PLACE_OTHER || place == PLACE_SUMMARY || has_findings) return true;
  if (place == PLACE_ROOT && !has_id && !has_verdict && text_is(type, "summary")) {
    r->summary = true;
    r->has_total = has_total;
    r->total = total;
    return true;
  }
  if (r->prior_targets) {
    if (place != PLACE_FINDING || !id.at || !verdict.at) return false;
    r->findings++;
    uint32_t previous = verdict_of(verdict);
    if (previous != TMT_V_KILLED || !values[0].at) return true;
    json_text evidence = values[FIELD_COUNT - 1];
    if (!text_is(evidence, "\"source-replay\"") && !text_is(evidence, "\"replayed\"") &&
        !text_is(evidence, "\"replayed-crash\"")) return true;
    size_t lo = 0, hi = r->prior_targets->count;
    while (lo < hi) {
      size_t mid = lo + (hi - lo) / 2;
      tmt_mutant *m = r->by_id[mid];
      int cmp = strncmp(m->id, id.at, id.len);
      if (!cmp && strlen(m->id) > id.len) cmp = 1;
      if (cmp < 0) { lo = mid + 1; continue; }
      if (cmp > 0) { hi = mid; continue; }
      if (!m->source_sha256[0] || m->rule == TMT_RULE_PR_REVERT) break;
      const char *strings[] = {m->source_sha256, m->file, tmt_rule_name(m->rule), m->original, m->replacement};
      const uint64_t numbers[] = {m->line, m->col, m->rule, m->mut_op_or_mode, m->param_u64};
      bool same_source = false, same_mutation = true;
      for (int k = 0; k < FIELD_COUNT - 1; k++) {
        tmt_strbuf expected;
        sb_init(&expected);
        if (k < 5) sb_append_json_escaped(&expected, strings[k]);
        else sb_appendf(&expected, "%" PRIu64, numbers[k - 5]);
        bool equal = expected.data && text_is(values[k], expected.data);
        sb_free(&expected);
        if (k == 0) same_source = equal;
        else if (!equal) same_mutation = false;
      }
      if (tmt_reuse_kill(previous, m->verdict, same_source, same_mutation)) {
        m->verdict = TMT_V_KILLED;
        snprintf(m->evidence, sizeof(m->evidence), "prior-report");
        r->selected++;
      }
      break;
    }
    return true;
  }
  return take_finding(r, id, verdict, detail);
}

/* One value and the space around it */
static bool read_value(report_reader *r, report_place place, int depth) {
  json_text text;
  bool ok;
  if (depth >= REPORT_DEPTH_MAX) return false;
  skip_ws(r);
  if (!*r->p) return false;
  if (*r->p == '{') {
    ok = read_object(r, place, depth);
  } else if (place == PLACE_FINDING) {
    ok = take_finding(r, (json_text){0}, (json_text){0}, (json_text){0});
  } else if (*r->p == '[') {
    ok = read_array(r, place, depth);
  } else {
    ok = *r->p == '"' ? read_string(r, &text) : read_scalar(r);
  }
  if (ok) skip_ws(r);
  return ok;
}

int tmt_prior_kills(const char *path, char **snapshot, tmt_mutant_list *mutants, char *err, size_t cap) {
  size_t len = 0;
  /* Validate once before the build, then match against those same bytes. */
  if (!*snapshot) {
    *snapshot = read_stream(path, &len);
    if (*snapshot && memchr(*snapshot, 0, len)) {
      free(*snapshot);
      *snapshot = NULL;
    }
  }
  const char *buf = *snapshot;
  report_reader r = {.p = buf, .prior_targets = mutants};
  if (mutants->count) {
    r.by_id = calloc(mutants->count, sizeof(*r.by_id));
    if (!r.by_id) {
      snprintf(err, cap, "out of memory indexing prior kills");
      return -1;
    }
    for (size_t i = 0; i < mutants->count; i++) r.by_id[i] = &mutants->items[i];
    qsort(r.by_id, mutants->count, sizeof(*r.by_id), compare_prior_id);
  }
  bool valid = buf && read_value(&r, PLACE_ROOT, 0) && r.whole && !*r.p;
  free(r.by_id);
  if (!valid || (r.has_total && r.total != r.findings)) {
    if (valid)
      snprintf(err, cap, "--skip-killed-from: summary.mutants_total does not match %zu findings in '%.300s'", r.findings, path);
    else
      snprintf(err, cap, "--skip-killed-from: expected a readable JSON report with evaluation=complete from '%.300s'", path);
    for (size_t i = 0; i < mutants->count; i++) {
      tmt_mutant *m = &mutants->items[i];
      if (!strcmp(m->evidence, "prior-report")) {
        m->verdict = 0;
        m->evidence[0] = 0;
      }
    }
    return -1;
  }
  return (int)r.selected;
}

static int load_report(tmt_config *cfg, const char *path, const char *buf, char *err, size_t err_cap) {
  report_reader r = { .p = buf, .cfg = cfg };
  skip_ws(&r);
  for (bool first = true; *r.p; first = false) {
    const bool apart = first || (!r.whole && memchr(r.end, '\n', (size_t)(r.p - r.end)));
    r.summary = false;
    if (apart && *r.p == '{' && read_value(&r, PLACE_ROOT, 0) && (first || (!r.whole && !r.summary))) continue;
    snprintf(err, err_cap, "--candidates-from: '%.300s' %s", path,
             r.why ? r.why : "is not a complete tmtc JSON or JSONL report");
    return -1;
  }
  /* Cut between two lines, the rest reads as a whole report: the mutants after the cut would be
     left out in silence */
  if (r.has_total && r.total != r.findings) {
    snprintf(err, err_cap, "--candidates-from: '%.300s' holds %zu findings, but its summary counts another number: "
                           "the report is cut short (for a selection of findings, leave the summary line out)",
             path, r.findings);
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
  if (r.held) {
    /* With --quiet too, as when they were held back: this run does not judge them either */
    fprintf(stderr, "targeted-mutation-c: warning: --candidates-from: %zu mutants the report ignores as code that sends "
                    "signals are left out; --allow-signal-code selects them, only in a VM or container with its own PID "
                    "namespace\n", r.held);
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

bool tmt_candidate_matches(const tmt_config *cfg, tmt_mutant *m, bool filtered) {
  bool any = !cfg->candidates_selected;
  m->explicit_candidate = false;
  for (size_t i = 0; i < cfg->candidate_count; i++) {
    tmt_candidate *c = &cfg->candidates[i];
    /* A report can be narrowed by rule. A directly requested ID needs an eligible match. */
    if (filtered && c->direct) continue;
    if (strncmp(m->id, c->prefix, strlen(c->prefix)) != 0) continue;
    c->matched = true;
    if (c->direct) m->explicit_candidate = true;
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

/* What a text that cannot be checked is taken to call: it is refused like one that sends signals. UNRECORDED:
   the text that was compiled, of which tmt-cc left no whole record */
static const char UNREADABLE[] = "", UNRECORDED[] = "";

typedef struct c_token_s {
  const char *at;
  size_t len; /* 0 at the end; a string or character literal is one token */
} c_token;

static bool is_word_char(char c) {
  return isalnum((unsigned char)c) || c == '_';
}

static bool token_is(c_token t, const char *want) {
  return t.len == strlen(want) && memcmp(t.at, want, t.len) == 0;
}

/* Whether the token is one of the words of a list that ends with NULL */
static bool token_among(c_token t, const char *const *words) {
  while (*words && !token_is(t, *words)) words++;
  return *words != NULL;
}

/* The text as the compiler takes it apart: a line that ends with a backslash (GCC and Clang allow blanks
   after it) goes on with the next one, and \r\n or a lone \r ends a line like \n. NULL without memory */
static char *join_lines(const char *src) {
  char *text = malloc(strlen(src) + 1);
  if (!text) return NULL;
  size_t n = 0;
  for (const char *s = src; *s;) {
    const char *end = s;
    if (*s == '\\') end += 1 + strspn(s + 1, " \t\v\f");
    if (*end != '\n' && *end != '\r') {
      text[n++] = *s++;
      continue;
    }
    if (end == s) text[n++] = '\n';
    s = end + (end[0] == '\r' && end[1] == '\n' ? 2 : 1);
  }
  text[n] = '\0';
  return text;
}

/* The end of a raw string of C++ from its quote on, R"mark( ... )mark"; NULL when it is none */
static const char *raw_string_end(const char *quote) {
  const char *mark = quote + 1;
  const size_t len = strcspn(mark, "() \\\"\t\v\f\n");
  if (len > 16 || mark[len] != '(') return NULL;
  for (const char *s = strchr(mark, ')'); s; s = strchr(s + 1, ')')) {
    if (strncmp(s + 1, mark, len) == 0 && s[1 + len] == '"') return s + len + 2;
  }
  return NULL;
}

/* The next token of a text of join_lines from *p on, comments left out; moves *p past it. *new_line is set
   when a line ends before it (a line end in a comment ends no directive). raw: R"( starts a raw string */
static c_token next_token(const char **p, bool raw, bool *new_line) {
  static const char *const raw_prefixes[] = { "R", "LR", "uR", "UR", "u8R", NULL };
  const char *s = *p;
  for (;;) {
    for (; isspace((unsigned char)*s); s++) {
      if (*s == '\n') *new_line = true;
    }
    if (s[0] == '/' && s[1] == '/') {
      s += strcspn(s, "\n");
    } else if (s[0] == '/' && s[1] == '*') {
      const char *end = strstr(s + 2, "*/");
      s = end ? end + 2 : s + strlen(s);
    } else {
      break;
    }
  }
  const char *start = s;
  if (*s == '"' || *s == '\'') {
    s++;
    while (*s && *s != *start && *s != '\n') s += s[0] == '\\' && s[1] && s[1] != '\n' ? 2 : 1;
    if (*s == *start) s++;
  } else if (isdigit((unsigned char)*s)) {
    /* 1'000 of C23 and C++14 */
    while (is_word_char(*s) || (*s == '\'' && is_word_char(s[1]))) s++;
  } else if (is_word_char(*s)) {
    while (is_word_char(*s)) s++;
    const char *end = raw && *s == '"' && token_among((c_token){ start, (size_t)(s - start) }, raw_prefixes)
                        ? raw_string_end(s) : NULL;
    if (end) {
      start = s;
      s = end;
    }
  } else if (s[0] == '-' && (s[1] == '>' || s[1] == '-')) {
    s += 2;
  } else if (*s) {
    s++;
  }
  *p = s;
  return (c_token){ start, (size_t)(s - start) };
}

static bool is_name(c_token t) {
  return t.len && is_word_char(*t.at) && !isdigit((unsigned char)*t.at);
}

/* A name with a small letter in it that no expression follows, as a type has and a macro rarely has */
static bool is_type_like(c_token t) {
  static const char *const before_expression[] = { "return", "else", "do", "case", "and", "or", "not", "throw", "co_return",
                                                   "co_yield", "co_await", "__extension__", NULL };
  if (!is_name(t) || token_among(t, before_expression)) return false;
  for (size_t i = 0; i < t.len; i++) {
    if (islower((unsigned char)t.at[i])) return true;
  }
  return false;
}

/* A keyword that only a declaration has in front of a name (goto: a label) */
static bool declares(c_token t) {
  static const char *const words[] = {
    "void", "bool", "_Bool", "char", "short", "int", "long", "signed", "unsigned", "float", "double", "const", "volatile",
    "static", "extern", "inline", "__inline", "__inline__", "register", "typedef", "struct", "union", "enum", "goto", NULL,
  };
  return token_among(t, words);
}

static bool token_in(c_token t, const char *punctuation) {
  return t.len == 1 && strchr(punctuation, *t.at) != NULL;
}

/* Whether the name between these tokens is one a declaration gives, whatever the names around it are:
   int kill, struct x kill, int *kill, struct x *kill, int (kill), int (*kill), void Foo::kill. before: the
   latest first */
static bool is_declared(const c_token before[4], c_token after) {
  static const char *const tags[] = { "struct", "union", "enum", NULL };
  const bool pointer = token_in(before[0], "*&");
  /* Without a blank: in `int x ::kill` as macros may leave it, the name is the global one */
  const bool scoped = token_is(before[0], ":") && token_is(before[1], ":") && is_name(before[2]) &&
                      before[2].at + before[2].len == before[1].at;
  if (scoped) return declares(before[3]);
  if (declares(before[0]) || (is_name(before[0]) && token_among(before[1], tags))) return true;
  if (pointer && (declares(before[1]) || (is_name(before[1]) && token_among(before[2], tags)))) return true;
  if (!token_is(after, ")")) return false; /* int(kill(p, 9)) of C++ converts what the call returns */
  return token_is(before[0], "(") ? declares(before[1]) : pointer && token_is(before[1], "(") && declares(before[2]);
}

static const char *const signal_calls[] = {
  "kill", "killpg", "tkill", "tgkill", "pthread_kill", "raise", "gsignal", "sigqueue", "pthread_sigqueue",
  "pidfd_send_signal", "rt_sigqueueinfo", "rt_tgsigqueueinfo", NULL,
};

/* The function of signal_calls a word names, itself or by the number of its system call; NULL for none */
static const char *signal_call_named(c_token word) {
  static const char *const prefixes[] = { "SYS_", "__NR_" };
  for (size_t i = 0; i < sizeof(prefixes) / sizeof(prefixes[0]); i++) {
    const size_t len = strlen(prefixes[i]);
    if (word.len <= len || memcmp(word.at, prefixes[i], len) != 0) continue;
    word.at += len;
    word.len -= len;
    break;
  }
  size_t k = 0;
  while (signal_calls[k] && !token_is(word, signal_calls[k])) k++;
  return signal_calls[k];
}

/* Whether the name before `rest`, in code or in the body of a macro, can send a signal there: gathers what
   tmt_signal_use judges */
static bool name_sends_signal(const c_token before[4], const char *rest, bool raw, bool in_macro) {
  bool new_line = false;
  const c_token after = next_token(&rest, raw, &new_line);
  /* a...kill is no member */
  const bool member = token_is(before[0], "->") || (token_is(before[0], ".") && !token_is(before[1], "."));
  /* What follows a directive between the name and its arguments is not looked for */
  const bool called = token_is(after, "(") || (new_line && token_in(after, "#%"));
  const bool label = token_in(before[0], ";{}") && token_is(after, ":");
  const bool discarded = token_is(before[0], ")") && token_is(before[1], "void") && token_is(before[2], "(");
  return tmt_signal_use(member, is_declared(before, after), in_macro, called,
                        is_type_like(before[0]) || label || discarded);
}

/* Where a token stands. A directive lasts to the end of its line */
typedef enum { IN_CODE, IN_MACRO, IN_DIRECTIVE } text_place;

/* Reads the name of a directive after its #, and the name of the macro that it defines */
static text_place read_directive(const char **p, bool raw) {
  const char *ahead = *p;
  bool new_line = false;
  const c_token name = next_token(&ahead, raw, &new_line);
  if (new_line || !name.len) return IN_DIRECTIVE;
  *p = ahead;
  if (token_is(name, "pragma")) return IN_CODE; /* its text may be code: omp parallel if(...) */
  if (!token_is(name, "define")) return IN_DIRECTIVE;
  if (next_token(&ahead, raw, &new_line).len && !new_line) *p = ahead;
  return IN_MACRO;
}

/* tmt_source_signal_call for a text of join_lines */
static const char *first_signal_call(const char *text, bool raw) {
  text_place place = IN_CODE;
  c_token before[4] = { { 0 } }; /* the last tokens of the code, or of the directive; the latest first */
  bool new_line = true, directive = false;
  for (const char *p = text;; new_line = false) {
    const c_token word = next_token(&p, raw, &new_line);
    if (!word.len) return NULL;
    if (new_line) {
      const bool hash = token_is(word, "#") || (token_is(word, "%") && *p == ':');
      /* The tokens before a directive, and its own, say nothing about those after its line */
      if (directive || hash) memset(before, 0, sizeof(before));
      directive = hash;
      place = IN_CODE;
      if (hash) {
        if (*word.at == '%') p++;
        place = read_directive(&p, raw);
        continue;
      }
    }
    const char *call = place == IN_DIRECTIVE ? NULL : signal_call_named(word);
    if (call && name_sends_signal(before, p, raw, place == IN_MACRO)) return call;
    before[3] = before[2];
    before[2] = before[1];
    before[1] = before[0];
    before[0] = word;
  }
}

const char *tmt_source_signal_call(const char *src) {
  char *text = join_lines(src);
  if (!text) return UNREADABLE;
  const char *call = first_signal_call(text, false);
  /* R"( starts a raw string in C++ and GNU C, and is a macro and a string in C: read both ways */
  if (!call && strstr(text, "R\"")) call = first_signal_call(text, true);
  free(text);
  return call;
}

const char *tmt_text_signal_call(const char *text, size_t len) {
  /* A NUL byte would end the search before the end of the text */
  return text && strlen(text) == len ? tmt_source_signal_call(text) : UNREADABLE;
}

static const char *signal_call_in_file(const char *abs_proj, const char *file, bool *missing) {
  char path[PATH_MAX];
  int n = file[0] == '/' ? snprintf(path, sizeof(path), "%s", file) : snprintf(path, sizeof(path), "%s/%s", abs_proj, file);
  if (n < 0 || (size_t)n >= sizeof(path)) return UNREADABLE;
  size_t len = 0;
  char *src = tmt_read_file(path, &len);
  struct stat st;
  *missing = !src && errno == ENOENT && lstat(path, &st) != 0 && errno == ENOENT;
  const char *call = tmt_text_signal_call(src, len);
  free(src);
  return call;
}

/* What the file a pr-revert mutant puts back calls: the change may have taken the call out. Git that
   cannot show the old text now may show it when the mutant runs; a file the change added has none to put back */
static const char *signal_call_before(const tmt_config *cfg, const char *abs_proj, const char *file) {
  size_t len = 0;
  char *src = tmt_git_file_at(abs_proj, cfg->since_rev, file, &len);
  const char *call = !src && tmt_git_file_absent(abs_proj, cfg->since_rev, file) ? NULL : tmt_text_signal_call(src, len);
  free(src);
  return call;
}

/* One line of TMT_SIGNAL_SOURCES */
typedef struct signal_record_s {
  uint64_t build_id;
  uint32_t first, count; /* the site IDs it speaks of */
  const char *call;      /* NULL: none */
  const char *file;
  size_t file_len;
} signal_record;

/* Eight hex digits, all of a number as the record writes it, or half of it; moves *p past them */
static bool read_record_hex(const char **p, uint32_t *value) {
  *value = 0;
  for (int i = 0; i < 8; i++, (*p)++) {
    if (!isxdigit((unsigned char)**p)) return false;
    *value = tmt_hex_next(*value, (uint8_t)**p);
  }
  return true;
}

/* False unless the line is one that tmt-cc writes; end: its \n */
static bool read_signal_record(const char *line, const char *end, signal_record *r) {
  uint32_t high, low;
  if (!read_record_hex(&line, &high) || !read_record_hex(&line, &low) || *line++ != '\t' ||
      !read_record_hex(&line, &r->first) || *line++ != '\t' || !read_record_hex(&line, &r->count) || *line++ != '\t') return false;
  r->build_id = (uint64_t)high << 32 | low;
  const c_token call = { line, strcspn(line, "\t\n") };
  r->file = line + call.len + 1;
  if (call.at[call.len] != '\t' || r->file >= end) return false;
  r->file_len = (size_t)(end - r->file);
  r->call = token_is(call, "?") ? UNREADABLE : signal_call_named(call);
  return r->call || token_is(call, "-");
}

const char *tmt_compiled_signal_call(const tmt_compile_checks *compiled, const char *file, uint32_t site_id) {
  if (!compiled->text || strlen(compiled->text) != compiled->len) return UNRECORDED;
  const char *call = NULL;
  bool recorded = false;
  for (const char *line = compiled->text; *line;) {
    const char *end = strchr(line, '\n');
    signal_record r;
    /* A damaged line may have been the one that names the call */
    if (!end || !read_signal_record(line, end, &r)) return UNRECORDED;
    line = end + 1;
    if (r.build_id != compiled->build_id || r.file_len != strlen(file) || memcmp(r.file, file, r.file_len) != 0) continue;
    if (r.call) call = r.call;
    recorded |= tmt_site_recorded(r.first, r.count, site_id);
  }
  return call ? call : recorded ? NULL : UNRECORDED;
}

/* What the file of the mutants from i on calls: its text now, and as each object of it was compiled (the build
   may have changed it since) */
static const char *signal_call_of_target(const char *abs_proj, const tmt_compile_checks *compiled,
                                         const tmt_mutant_list *mutants, size_t i, bool *missing) {
  const char *file = mutants->items[i].file;
  *missing = false;
  const char *call = signal_call_in_file(abs_proj, file, missing);
  /* A removed generated input still has a compile-time signal check for each probe. */
  if (*missing && compiled) call = NULL;
  const tmt_mutant *last = NULL;
  for (; !call && compiled && i < mutants->count && strcmp(mutants->items[i].file, file) == 0; i++) {
    const tmt_mutant *m = &mutants->items[i];
    /* Read from the source by tmtc itself: no object holds it */
    if (m->rule == TMT_RULE_PR_REVERT || (m->site_id == TMT_RT_MAX_SITES && !m->probe_eligible)) continue;
    if (last && last->site_id == m->site_id) continue;
    last = m;
    call = tmt_compiled_signal_call(compiled, file, m->site_id);
  }
  return call;
}

bool tmt_mutant_held_for_signals(const tmt_mutant *m) {
  return m->verdict == TMT_V_IGNORED && strncmp(m->detail, SIGNAL_DETAIL, strlen(SIGNAL_DETAIL)) == 0;
}

uint32_t tmt_refuse_signal_targets(const tmt_config *cfg, const char *abs_proj, const tmt_compile_checks *compiled,
                                   tmt_mutant_list *mutants, char *err, size_t err_cap) {
  const char *last = "", *call = NULL;
  char first[700] = "";
  bool said = false, missing = false;
  uint32_t open = 0, refused = 0;
  for (size_t i = 0; i < mutants->count; i++) {
    tmt_mutant *m = &mutants->items[i];
    if (m->verdict != 0) continue; /* a tmt:ignore covers it: it does not run anyway */
    open++;
    if (strcmp(m->file, last) != 0) { /* the mutants of a file stand together */
      last = m->file;
      call = signal_call_of_target(abs_proj, compiled, mutants, i, &missing);
      said = false;
    }
    const char *why = call;
    if (!why && missing && (!m->probe_eligible || !m->source_sha256[0] || m->rule == TMT_RULE_PR_REVERT))
      why = UNREADABLE;
    if (!why && m->rule == TMT_RULE_PR_REVERT) why = signal_call_before(cfg, abs_proj, m->file);
    if (!why) continue;
    refused++;
    char clean[600], reason[700];
    tmt_sanitize_terminal(m->file, clean, sizeof(clean));
    if (why == UNRECORDED) {
      snprintf(reason, sizeof(reason), "%s was compiled without a record of what it called then (%s in the work "
                                       "directory is missing or damaged)", clean, TMT_SIGNAL_SOURCES);
    } else if (!why[0]) snprintf(reason, sizeof(reason), "%s cannot be read to check it for calls that send signals", clean);
    else snprintf(reason, sizeof(reason), "%s calls %s()", clean, why);
    if (!first[0]) snprintf(first, sizeof(first), "%s", reason);
    if (!said) {
      /* With --quiet too: such a mutant has ended a login session */
      said = true;
      fprintf(stderr, "targeted-mutation-c: warning: %s: a mutant of it may signal processes outside the test, up to "
                      "all of this user's; ", reason);
      if (cfg->allow_signal_code) {
        fprintf(stderr, "with --allow-signal-code its mutants run, so run analyze in a VM or container with its own "
                        "PID namespace\n");
      } else {
        fprintf(stderr, "its mutants are ignored. Pass --allow-signal-code to run them, only in a VM or container with "
                        "its own PID namespace. Mutants of other files, which may pass it a PID, are not held back\n");
      }
    }
    if (cfg->allow_signal_code) continue;
    m->verdict = TMT_V_IGNORED;
    m->suppressed = 1;
    snprintf(m->evidence, sizeof(m->evidence), "static");
    if (why == UNRECORDED) {
      snprintf(m->detail, sizeof(m->detail), SIGNAL_DETAIL "no whole record of what the file called when it was compiled "
                                             "(--allow-signal-code)");
    } else if (!why[0]) snprintf(m->detail, sizeof(m->detail), SIGNAL_DETAIL "the file cannot be checked (--allow-signal-code)");
    else snprintf(m->detail, sizeof(m->detail), SIGNAL_DETAIL "the file calls %s() (--allow-signal-code)", why);
  }
  const uint32_t plan = tmt_signal_plan(cfg->allow_signal_code, open, refused);
  if (plan == TMT_SIGNAL_REFUSE_RUN && err) {
    snprintf(err, err_cap, "all %u mutants to judge are in code that sends signals (first: %.200s), and are not run without "
                           "--allow-signal-code; leave such files out with --exclude", refused, first);
  }
  return plan;
}
