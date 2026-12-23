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
  char *exact = realloc(sb.data, sb.len + 1); /* a list may be large, and a read past it shows under ASan */
  return exact ? exact : sb.data;
}

/* ---- A report: one JSON object (--format json), or a summary and findings on lines of their own
   (jsonl; a finding may span lines, as jq prints them) ---- */

typedef struct report_reader_s {
  const char *p; /* NUL-terminated */
  tmt_config *cfg;
  size_t findings, selected;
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
typedef enum { PLACE_ROOT, PLACE_FINDINGS, PLACE_FINDING, PLACE_OTHER } report_place;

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

static bool take_finding(report_reader *r, json_text id, json_text verdict_name) {
  r->findings++;
  const uint32_t verdict = verdict_of(verdict_name);
  if (!id.at || id.len != ID_MAX || !is_id_prefix(id.at, id.len) || !verdict) {
    r->why = "has a finding without an ID and a verdict of tmtc";
    return false;
  }
  /* Another suite changes none of these; whatever else there is was left open */
  if (verdict == TMT_V_KILLED || verdict == TMT_V_IGNORED || verdict == TMT_V_NON_VIABLE) return true;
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
  json_text id = {0}, verdict = {0}, type = {0};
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
    json_text *into = is_id ? &id : is_verdict ? &verdict : is_type ? &type : NULL;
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
  if (has_findings) r->whole = true;
  if (place == PLACE_OTHER || has_findings) return true;
  if (place == PLACE_ROOT && !has_id && !has_verdict && text_is(type, "summary")) {
    r->summary = true;
    r->has_total = has_total;
    r->total = total;
    return true;
  }
  return take_finding(r, id, verdict);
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
    ok = take_finding(r, (json_text){0}, (json_text){0});
  } else if (*r->p == '[') {
    ok = read_array(r, place, depth);
  } else {
    ok = *r->p == '"' ? read_string(r, &text) : read_scalar(r);
  }
  if (ok) skip_ws(r);
  return ok;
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

/* The next token from *p on, comments left out; moves *p past it */
static c_token next_token(const char **p) {
  const char *s = *p;
  for (;;) {
    while (isspace((unsigned char)*s)) s++;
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
    while (*s && *s != *start && *s != '\n') s += s[0] == '\\' && s[1] ? 2 : 1;
    if (*s) s++;
  } else if (is_word_char(*s)) {
    while (is_word_char(*s)) s++;
  } else if (s[0] == '-' && s[1] == '>') {
    s += 2;
  } else if (*s) {
    s++;
  }
  *p = s;
  return (c_token){ start, (size_t)(s - start) };
}

/* `int kill(`: a word before the name makes it a declaration, but for the few that start an expression */
static bool starts_declaration(c_token before) {
  return before.len && is_word_char(*before.at) && !token_is(before, "return") && !token_is(before, "else") &&
         !token_is(before, "do");
}

const char *tmt_source_signal_call(const char *src) {
  static const char *const calls[] = { "kill", "killpg", "tgkill", "sigqueue", "pidfd_send_signal" };
  c_token before = {0};
  for (const char *p = src;;) {
    const c_token word = next_token(&p);
    if (!word.len) return NULL;
    const char *name = NULL;
    for (size_t i = 0; i < sizeof(calls) / sizeof(calls[0]); i++) {
      if (token_is(word, calls[i])) name = calls[i];
    }
    if (name && !token_is(before, ".") && !token_is(before, "->") && !starts_declaration(before)) {
      const char *ahead = p;
      c_token after = next_token(&ahead);
      if (token_is(before, "(") && token_is(after, ")")) after = next_token(&ahead); /* (kill)(pid, 9) */
      if (token_is(after, "(")) return name;
    }
    before = word;
  }
}

void tmt_warn_signal_targets(const char *abs_proj, const tmt_mutant_list *mutants) {
  const char *last = "";
  for (size_t i = 0; i < mutants->count; i++) {
    const char *file = mutants->items[i].file;
    if (strcmp(file, last) == 0) continue; /* the mutants of a file stand together */
    last = file;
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
