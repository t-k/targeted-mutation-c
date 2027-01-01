#define _XOPEN_SOURCE 700
#ifdef __APPLE__
#define _DARWIN_C_SOURCE
#endif

#include "tmt_internal.h"
#include "tmt_gate_policy.h"

#include <ctype.h>
#include <errno.h>
#include <math.h>
#include <signal.h>
#include <fcntl.h>
#include <limits.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

void tmt_config_init_defaults(tmt_config *cfg) {
  memset(cfg, 0, sizeof(*cfg));
  snprintf(cfg->subcommand, sizeof(cfg->subcommand), "analyze");
  snprintf(cfg->project_dir, sizeof(cfg->project_dir), ".");
  cfg->profile = TMT_PROFILE_TARGETED;
  cfg->format = TMT_FMT_AUTO;
  cfg->jobs = 1;
  cfg->proof_failure_exit = 10;
  cfg->timeout_sec = 0.0; /* adaptive 5s + 5 * baseline */
  cfg->baseline_timeout_sec = 120.0;
  cfg->baseline_timeout_source = "default";
  cfg->build_timeout_sec = 300.0;
  cfg->kill_grace_sec = 2.0;
  cfg->min_score = -1.0;
  cfg->timeout_recheck_serial = true;
  cfg->fail_on_gaps = true;
}

/* Whether a target ends in :N or :N-M after a name (no * or ?): the digits in first and
   last (last empty for :N) */
bool tmt_target_looks_like_range(const char *t, char first[32], char last[32]) {
  const char *c = strrchr(t, ':');
  if (!c || c == t || strpbrk(t, "*?")) return false; /* the globs tmt_glob_match knows ([ is a letter) */
  const char *p = c + 1;
  size_t n = strspn(p, "0123456789");
  if (n == 0 || n >= 32) return false;
  memcpy(first, p, n);
  first[n] = '\0';
  last[0] = '\0';
  if (p[n] == '\0') return true;
  if (p[n] != '-') return false;
  size_t m = strspn(p + n + 1, "0123456789");
  if (m == 0 || m >= 32 || p[n + 1 + m] != '\0') return false;
  memcpy(last, p + n + 1, m);
  last[m] = '\0';
  return true;
}

static int set_proof_exit(tmt_config *cfg, const char *value, char *err, size_t cap) {
  char *end;
  long code = strtol(value, &end, 10);
  if (*end || code < 1 || code > 125) {
    snprintf(err, cap, "--proof-failure-exit (proof_failure_exit) expects an integer from 1 to 125");
    return -1;
  }
  cfg->proof_failure_exit = (int)code;
  return 0;
}

static int add_exit_code_list(uint64_t mask[2], bool *has, const char *value, const char *opt,
                              char *err, size_t cap) {
  if (!value || !value[0]) {
    snprintf(err, cap, "%s expects comma-separated integers from 1 to 125", opt);
    return -1;
  }
  const char *p = value;
  while (*p == ' ' || *p == '\t') p++;
  const char *end_all = value + strlen(value);
  while (end_all > p && (end_all[-1] == ' ' || end_all[-1] == '\t')) end_all--;
  if (p < end_all && *p == '[' && end_all[-1] == ']') {
    p++;
    end_all--;
  }
  bool added = false;
  while (p < end_all) {
    while (p < end_all && (*p == ' ' || *p == '\t')) p++;
    if (p >= end_all) {
      snprintf(err, cap, "%s expects comma-separated integers from 1 to 125", opt);
      return -1;
    }
    const char *comma = (const char *)memchr(p, ',', (size_t)(end_all - p));
    const char *tok_end = comma ? comma : end_all;
    const char *te = tok_end;
    while (te > p && (te[-1] == ' ' || te[-1] == '\t')) te--;
    if (te == p) {
      snprintf(err, cap, "%s expects comma-separated integers from 1 to 125", opt);
      return -1;
    }
    char num[32];
    size_t nlen = (size_t)(te - p);
    if (nlen >= sizeof(num)) {
      snprintf(err, cap, "%s expects comma-separated integers from 1 to 125", opt);
      return -1;
    }
    memcpy(num, p, nlen);
    num[nlen] = '\0';
    char *ep = NULL;
    errno = 0;
    long code = strtol(num, &ep, 10);
    if (ep == num || *ep != '\0' || errno == ERANGE || code < 1 || code > 125) {
      snprintf(err, cap, "%s expects comma-separated integers from 1 to 125 (got '%s')", opt, num);
      return -1;
    }
    mask[(unsigned)code / 64u] |= (1ULL << ((unsigned)code % 64u));
    added = true;
    if (!comma) break;
    p = comma + 1;
    if (p == end_all) {
      snprintf(err, cap, "%s expects comma-separated integers from 1 to 125", opt);
      return -1;
    }
  }
  if (!added) {
    snprintf(err, cap, "%s expects comma-separated integers from 1 to 125", opt);
    return -1;
  }
  *has = true;
  return 0;
}

int tmt_classify_test_exit(const tmt_config *cfg, int exit_code, int term_sig, const char *resource_error) {
  if (term_sig == 0 && exit_code == 0) return TMT_TEST_EXIT_PASS;
  if (tmt_test_execution_error(resource_error != NULL, term_sig == SIGKILL, term_sig == 0, (uint32_t)exit_code)) return TMT_TEST_EXIT_ERROR;
  if (!cfg->has_test_killed_exit && !cfg->has_test_error_exit) return TMT_TEST_EXIT_KILLED;
  if (cfg->has_test_killed_exit) {
    if (term_sig != 0) return TMT_TEST_EXIT_ERROR;
    if (exit_code >= 1 && exit_code <= 125 &&
        (cfg->test_killed_exit_mask[(unsigned)exit_code / 64u] & (1ULL << ((unsigned)exit_code % 64u))) != 0) {
      return TMT_TEST_EXIT_KILLED;
    }
    return TMT_TEST_EXIT_ERROR;
  }
  if (cfg->has_test_error_exit) {
    if (term_sig == 0 && exit_code >= 1 && exit_code <= 125 &&
        (cfg->test_error_exit_mask[(unsigned)exit_code / 64u] & (1ULL << ((unsigned)exit_code % 64u))) != 0) {
      return TMT_TEST_EXIT_ERROR;
    }
    return TMT_TEST_EXIT_KILLED;
  }
  return TMT_TEST_EXIT_KILLED;
}

void tmt_format_slow_baseline_note(const tmt_config *cfg, double baseline_sec, double mutant_timeout,
                                   char *out, size_t cap) {
  if (!out || cap == 0) return;
  out[0] = '\0';
  if (!cfg || baseline_sec <= 60.0) return;
  const char *mut_src = cfg->timeout_sec > 0 ? "explicit --timeout" : "default 5s + 5x baseline";
  if (cfg->baseline_timeout_sec == 0) {
    snprintf(out, cap,
             "[tmtc] baseline test took %.1fs (>60s): mutant --timeout is %.1fs (%s), --baseline-timeout is unlimited (%s)",
             baseline_sec, mutant_timeout, mut_src,
             cfg->baseline_timeout_source ? cfg->baseline_timeout_source : "default");
  } else {
    snprintf(out, cap,
             "[tmtc] baseline test took %.1fs (>60s): mutant --timeout is %.1fs (%s), --baseline-timeout is %gs (%s)",
             baseline_sec, mutant_timeout, mut_src, cfg->baseline_timeout_sec,
             cfg->baseline_timeout_source ? cfg->baseline_timeout_source : "default");
  }
}

static int set_min_score(tmt_config *cfg, const char *value, const char *source, char *err, size_t err_cap) {
  char *end;
  errno = 0;
  double score = strtod(value, &end);
  if (end == value || *end || errno == ERANGE || !isfinite(score) || score < 0 || score > 100) {
    snprintf(err, err_cap, "%s expects a percentage from 0 to 100", source);
    return -1;
  }
  cfg->min_score = score;
  return 0;
}

static int set_sanitizer_scope(tmt_config *cfg, const char *value, const char *source,
                               char *err, size_t err_cap) {
  if (strcmp(value, "oob-suspect") == 0) {
    cfg->sanitizer_scope = TMT_SAN_SCOPE_OOB_SUSPECT;
    return 0;
  }
  if (strcmp(value, "all") == 0) {
    cfg->sanitizer_scope = TMT_SAN_SCOPE_ALL;
    return 0;
  }
  snprintf(err, err_cap, "%s expects 'oob-suspect' or 'all' (got '%s')", source, value);
  return -1;
}

static bool parse_bool_strict(const char *value, bool *out) {
  if (strcmp(value, "true") == 0) *out = true;
  else if (strcmp(value, "false") == 0) *out = false;
  else return false;
  return true;
}

static bool parse_nonneg_double_strict(const char *value, double *out) {
  if (isspace((unsigned char)*value)) return false;
  char *end;
  errno = 0;
  double seconds = strtod(value, &end);
  if (end == value || *end || errno == ERANGE || !isfinite(seconds) || seconds < 0) return false;
  *out = seconds;
  return true;
}

static bool parse_int_range_strict(const char *value, int min, int max, int *out) {
  if (isspace((unsigned char)*value)) return false;
  char *end;
  errno = 0;
  long n = strtol(value, &end, 10);
  if (end == value || *end || errno == ERANGE || n < min || n > max) return false;
  *out = (int)n;
  return true;
}

/* INDEX/COUNT and nothing after it */
static bool parse_shard(const char *value, int *index, int *count) {
  char first[16];
  const char *slash = strchr(value, '/');
  if (!slash || (size_t)(slash - value) >= sizeof(first)) return false;
  memcpy(first, value, (size_t)(slash - value));
  first[slash - value] = '\0';
  return parse_int_range_strict(slash + 1, 1, INT_MAX, count) && parse_int_range_strict(first, 1, *count, index);
}

static bool parse_jobs(const char *value, int *out) {
  if (strcmp(value, "auto") != 0) return parse_int_range_strict(value, 1, 64, out);
  long ncpu = sysconf(_SC_NPROCESSORS_ONLN);
  *out = ncpu < 1 ? 1 : ncpu > 32 ? 32 : (int)ncpu;
  return true;
}

static bool parse_network(const char *value, bool *none) {
  if (strcmp(value, "none") == 0) *none = true;
  else if (strcmp(value, "inherit") == 0) *none = false;
  else return false;
  return true;
}

static bool parse_line_range(const char *spec, tmt_line_range *range) {
  const char *colon = strrchr(spec, ':');
  if (!colon || colon == spec || !isdigit((unsigned char)colon[1])) return false;
  size_t len = (size_t)(colon - spec);
  if (len >= sizeof(range->path)) return false;
  char *end;
  errno = 0;
  unsigned long first = strtoul(colon + 1, &end, 10);
  if (errno == ERANGE || first == 0 || first > UINT32_MAX) return false;
  unsigned long last = first;
  if (*end == '-') {
    if (!isdigit((unsigned char)end[1])) return false;
    last = strtoul(end + 1, &end, 10);
    if (errno == ERANGE || last < first || last > UINT32_MAX) return false;
  }
  if (*end) return false;
  memcpy(range->path, spec, len);
  range->path[len] = '\0';
  range->first = (uint32_t)first;
  range->last = (uint32_t)last;
  return true;
}

static int set_sanitizer_baseline_timeout(tmt_config *cfg, const char *value, const char *source,
                                          char *err, size_t err_cap) {
  if (!parse_nonneg_double_strict(value, &cfg->sanitizer_baseline_timeout_sec)) {
    snprintf(err, err_cap, "%s expects nonnegative seconds (0 for no limit)", source);
    return -1;
  }
  cfg->sanitizer_baseline_timeout_source = source;
  return 0;
}

static const char *known_flags[] = {
  "--dir", "--work-dir", "--config", "--no-config",
  "--build-cmd", "--build-cmd-file", "--test-cmd", "--test-file-cmd", "--test-files",
  "--include", "--exclude", "--lines", "--since", "--undo-changes", "--parse-arg", "--clone-exclude", "--clone-include",
  "--no-weakened-tests", "--include-headers",
  "--mutators", "--full", "--conventional", "--source-only", "--clone-preflight",
  "--rule", "--exclude-rule", "--candidate", "--candidates-from",
  "--deterministic", "--verify-survivors", "--verify-unreached",
  "--audit", "--audit-ignores", "--sanitizer-build-cmd", "--sanitizer-test-cmd", "--sanitizer-baseline-log",
  "--proof-cmd", "--proof-failure-exit", "--test-killed-exit", "--test-error-exit", "--sanitizer-scope", "--sanitizer-jobs", "--jobs", "-j", "--timeout", "--baseline-timeout", "--sanitizer-baseline-timeout", "--build-timeout",
  "--kill-grace", "--timeout-as-killed", "--timeout-recheck",
  "--after-abnormal-exit", "--after-failed-trial", "--network", "--shared-tmpdir",
  "--keep-instrumented-outputs", "--restore-outputs", "--allow-concurrent-runs",
  "--shard", "--checkpoint", "--checkpoint-reset-on-mismatch", "--report-only",
  "--baseline", "--write-baseline", "--replace-baseline",
  "--skip-killed-from", "--sample-prior-killed",
  "--format", "--out", "--json-out", "--jsonl-out", "--sarif-out",
  "--markdown-out", "--html-out", "--markdown-summary", "--emit-todos",
  "--from", "--trial-stderr", "--show-unreached", "--show-killed", "--show-non-viable",
  "--ignore-likely-equivalent", "--min-score", "--fail-on-gaps", "--no-fail-on-gaps", "--allow-signal-code",
  "--fail-on-empty", "--fail-on-parse-error", "--no-test-files",
  "--require-reached", "--quiet", "-q", "--verbose", "-v", "--progress",
  "--list", "--list-rules", "--version", "--help", "-h",
  NULL
};

static const char *suggest_flag(const char *unknown) {
  const char *best = NULL;
  int best_d = 4;
  for (int i = 0; known_flags[i]; i++) {
    int d = tmt_edit_distance(unknown, known_flags[i]);
    if (d < best_d) { best_d = d; best = known_flags[i]; }
  }
  return best;
}

static bool is_known_flag(const char *s) {
  if (!s || s[0] != '-') return false;
  for (int i = 0; known_flags[i]; i++) {
    if (strcmp(s, known_flags[i]) == 0) return true;
  }
  return false;
}

static bool is_known_flag_n(const char *s, size_t len) {
  for (int i = 0; known_flags[i]; i++) {
    if (strlen(known_flags[i]) == len && strncmp(s, known_flags[i], len) == 0) return true;
  }
  return false;
}

static bool has_unsafe_control_or_bidi(const char *buf, size_t len) {
  for (size_t i = 0; i < len; i++) {
    unsigned char c = (unsigned char)buf[i];
    if (c == 0 || (c < 0x20 && c != '\n' && c != '\r' && c != '\t')) return true;
    if (i + 2 < len && c == 0xe2 && (unsigned char)buf[i + 1] == 0x80 &&
        (unsigned char)buf[i + 2] >= 0xaa && (unsigned char)buf[i + 2] <= 0xae) return true;
  }
  return false;
}

static void trim_ws(char *s) {
  char *p = s;
  while (*p && isspace((unsigned char)*p)) p++;
  if (p != s) memmove(s, p, strlen(p) + 1);
  size_t n = strlen(s);
  while (n > 0 && isspace((unsigned char)s[n - 1])) s[--n] = '\0';
}

/* The quote that ends the string opened at open, or NULL. A backslash escapes in "..." only */
static char *closing_quote(char *open) {
  for (char *p = open + 1; *p; p++) {
    if (*p == '\\' && *open == '"' && p[1]) p++;
    else if (*p == *open) return p;
  }
  return NULL;
}

/* Take the blanks and the quotes off the value of a key, in place. Returns what is wrong with the
   value, or NULL: a value read otherwise than it was meant (a pattern with a stray quote matches no
   file) would change the run without a word. An unquoted value is taken as it stands. */
static const char *take_toml_value(char *v, bool list_ok) {
  trim_ws(v);
  if (!*v) return "the value is missing (\"\" is an empty string)";
  if (*v == '[' && !list_ok) {
    return "arrays are not supported: give one quoted string, and repeat the key for more "
           "(include, exclude, parse_arg, clone_exclude, clone_include)";
  }
  if (*v == '"' || *v == '\'') {
    char *end = closing_quote(v);
    if (!end) return "the closing quote is missing";
    if (end[1]) return "there is text after the closing quote";
    size_t n = (size_t)(end - v) - 1;
    memmove(v, v + 1, n);
    v[n] = '\0';
    return NULL;
  }
  for (char *p = v; *p; p++) {
    if (*p != '"' && *p != '\'') continue;
    p = closing_quote(p);
    if (!p) return "a quote is not closed";
  }
  return NULL;
}

static void strip_toml_comment(char *line) {
  char quote = 0;
  for (char *p = line; *p; p++) {
    if (quote == '"') {
      if (*p == '\\' && p[1]) { p++; continue; }
      if (*p == '"') quote = 0;
    } else if (quote == '\'') {
      if (*p == '\'') quote = 0;
    } else {
      if (*p == '"' || *p == '\'') quote = *p;
      else if (*p == '#') { *p = '\0'; return; }
    }
  }
}

/* cc_flags.c */
const char *tmt_cc_parse_arg_refusal(const char *prev, const char *arg);

/* Append one libclang-only parser argument; rejects overflow and control characters instead of
   truncating, and options that make libclang do more than parse */
static int add_parse_arg(tmt_config *cfg, const char *val, const char *where, char *err, size_t err_cap) {
  size_t len = strlen(val);
  if (len == 0) {
    snprintf(err, err_cap, "%sparse argument must not be empty", where);
    return -1;
  }
  if (len >= TMT_PARSE_ARG_LEN) {
    snprintf(err, err_cap, "%sparse argument exceeds maximum length (%d bytes; got %zu)",
             where, TMT_PARSE_ARG_LEN - 1, len);
    return -1;
  }
  for (size_t i = 0; i < len; i++) {
    unsigned char c = (unsigned char)val[i];
    if (c < 0x20 || c == 0x7f) {
      snprintf(err, err_cap, "%sparse argument contains a control character", where);
      return -1;
    }
  }
  if (cfg->parse_arg_count >= TMT_PARSE_ARG_MAX) {
    snprintf(err, err_cap, "%stoo many parse arguments (maximum %d)", where, TMT_PARSE_ARG_MAX);
    return -1;
  }
  const char *prev = cfg->parse_arg_count > 0 ? cfg->parse_args[cfg->parse_arg_count - 1] : NULL;
  const char *refused = tmt_cc_parse_arg_refusal(prev, val);
  if (refused) {
    snprintf(err, err_cap, "%sparse argument '%.80s' is refused: %s", where, val, refused);
    return -1;
  }
  memcpy(cfg->parse_args[cfg->parse_arg_count++], val, len + 1);
  return 0;
}

/* Append one clone inclusion in normalized form; duplicates are kept once */
static int add_clone_include(tmt_config *cfg, const char *val, const char *where, char *err, size_t err_cap) {
  char norm[TMT_CLONE_INCLUDE_LEN];
  char why[400];
  if (tmt_clone_include_normalize(val, norm, sizeof(norm), NULL, why, sizeof(why)) != 0) {
    snprintf(err, err_cap, "%s%s", where, why);
    return -1;
  }
  for (int i = 0; i < cfg->clone_include_count; i++) {
    if (strcmp(cfg->clone_includes[i], norm) == 0) return 0;
  }
  if (cfg->clone_include_count >= TMT_CLONE_INCLUDE_MAX) {
    snprintf(err, err_cap, "%stoo many clone inclusions (maximum %d)", where, TMT_CLONE_INCLUDE_MAX);
    return -1;
  }
  memcpy(cfg->clone_includes[cfg->clone_include_count++], norm, strlen(norm) + 1);
  return 0;
}

/* Append one clone exclusion in normalized form; duplicates are kept once */
static int add_clone_exclude(tmt_config *cfg, const char *val, const char *where, char *err, size_t err_cap) {
  char norm[TMT_CLONE_EXCLUDE_LEN];
  char why[400];
  if (tmt_clone_exclude_normalize(val, norm, sizeof(norm), why, sizeof(why)) != 0) {
    snprintf(err, err_cap, "%s%s", where, why);
    return -1;
  }
  for (int i = 0; i < cfg->clone_exclude_count; i++) {
    if (strcmp(cfg->clone_excludes[i], norm) == 0) return 0;
  }
  if (cfg->clone_exclude_count >= TMT_CLONE_EXCLUDE_MAX) {
    snprintf(err, err_cap, "%stoo many clone exclusions (maximum %d)", where, TMT_CLONE_EXCLUDE_MAX);
    return -1;
  }
  memcpy(cfg->clone_excludes[cfg->clone_exclude_count++], norm, strlen(norm) + 1);
  return 0;
}

static int copy_cmd_value(char *dst, size_t dst_cap, const char *val,
                          const char *source_path, int source_line, const char *name,
                          char *err, size_t err_cap) {
  size_t len = strlen(val);
  if (len >= dst_cap) {
    char msg[256];
    int mlen = snprintf(msg, sizeof(msg),
                        "%s exceeds maximum length (%zu bytes; got %zu); invoke make/cmake or a script instead",
                        name, dst_cap - 1, len);
    if (source_path && source_path[0] && err_cap > 0) {
      char line_suf[32];
      int slen = snprintf(line_suf, sizeof(line_suf), ":%d: ", source_line);
      size_t need = (size_t)(mlen > 0 ? mlen : 0) + (size_t)(slen > 0 ? slen : 0);
      size_t plen = strlen(source_path);
      if (need + 1 >= err_cap) {
        snprintf(err, err_cap, "%s", msg);
      } else if (plen + need + 1 <= err_cap) {
        snprintf(err, err_cap, "%s%s%s", source_path, line_suf, msg);
      } else {
        size_t avail = err_cap - 1 - need;
        if (avail > 3) {
          snprintf(err, err_cap, "...%s%s%s", source_path + (plen - (avail - 3)), line_suf, msg);
        } else {
          snprintf(err, err_cap, "%s", msg);
        }
      }
    } else {
      snprintf(err, err_cap, "%s", msg);
    }
    return -1;
  }
  memcpy(dst, val, len + 1);
  return 0;
}

/* The path an option names */
static int take_path(char *dst, size_t cap, const char *option, const char *value, char *err, size_t err_cap) {
  const size_t len = value ? strlen(value) : 0;
  const uint32_t kind = tmt_path_value(len ? (uint8_t)value[0] : 0, len, cap);
  if (kind == TMT_PATH_MISSING) {
    snprintf(err, err_cap, "%s requires a path, and got none", option);
    return -1;
  }
  if (kind == TMT_PATH_OPTION) {
    snprintf(err, err_cap, "%s requires a path, and got '%.100s' (put ./ before the name of a file that starts with -)",
             option, value);
    return -1;
  }
  if (kind == TMT_PATH_LONG) {
    snprintf(err, err_cap, "%s: the path exceeds the maximum length (%zu bytes; got %zu)", option, cap - 1, len);
    return -1;
  }
  memcpy(dst, value, len + 1);
  return 0;
}

/* The class of a section header, a trimmed line that starts with [ (TMT_SECTION_*, tmt_gate_policy.h) */
static uint32_t read_section(const char *line) {
  size_t len = strlen(line);
  const bool array = len >= 4 && line[1] == '['; /* [[name]] */
  const size_t brackets = array ? 2 : 1;
  if (len < 2 * brackets + 1 || line[len - 1] != ']' || (array && line[len - 2] != ']')) return TMT_SECTION_UNKNOWN;
  const char *name = line + brackets;
  const char *end = line + len - brackets;
  while (name < end && (*name == ' ' || *name == '\t')) name++;
  uint8_t first[TMT_SECTION_NAME_MAX + 1]; /* the part before any dot, ["c"] like [c]; cut past every name there is */
  uint32_t state = TMT_KEY_START, len_first = 0, code = 0;
  bool dotted = false;
  for (const char *p = name; p < end; p++) {
    const uint32_t from = state;
    const uint8_t c = (uint8_t)*p;
    state = tmt_key_next(from, c);
    if (state == TMT_KEY_BAD) return TMT_SECTION_UNKNOWN;
    if (state == TMT_KEY_START) dotted = true; /* the blanks before the first part are gone */
    const bool digit = from > TMT_KEY_HEX;
    code = digit ? tmt_hex_next(code, c) : 0;
    if (digit && state == TMT_KEY_BASIC && !tmt_is_scalar_value(code)) return TMT_SECTION_UNKNOWN;
    const bool text = state == TMT_KEY_BARE || (state == from && state != TMT_KEY_START && state != TMT_KEY_AFTER);
    /* The other escapes stand for characters that no name has */
    const bool escaped = state == TMT_KEY_BASIC && (from == TMT_KEY_ESCAPE || digit);
    if ((text || escaped) && !dotted && len_first < sizeof(first)) {
      first[len_first++] = text ? c : code < 128 ? (uint8_t)code : 0;
    }
  }
  if (state != TMT_KEY_BARE && state != TMT_KEY_AFTER) return TMT_SECTION_UNKNOWN;
  return tmt_section_class(first, len_first, array || dotted);
}

/* Where the text of another tool's section stands after the lines read so far */
typedef struct {
  uint32_t state; /* TMT_TOML_* */
  uint32_t depth; /* open arrays and inline tables */
} toml_scan;

/* Take one line of another tool's section: its keys are not looked at, only where its values end */
static void skip_foreign_line(toml_scan *scan, const char *line) {
  for (const char *p = line; *p;) {
    if (scan->state == TMT_TOML_PLAIN && *p == '#') break;
    if (*p == '\\' && p[1] && (scan->state == TMT_TOML_BASIC || scan->state == TMT_TOML_ML_BASIC)) {
      p += 2;
      continue;
    }
    uint32_t run = 1; /* of the same character; more than 5 quotes end no string */
    while (run < 5 && p[run] == *p) run++;
    const uint32_t next = tmt_toml_state_next(scan->state, (uint8_t)*p, run);
    scan->depth = tmt_toml_depth_next(scan->state, (uint8_t)*p, scan->depth);
    p += tmt_toml_step(scan->state, next, run);
    scan->state = next;
  }
  /* A string in single quotes ends with its line at the latest */
  if (scan->state == TMT_TOML_BASIC || scan->state == TMT_TOML_LITERAL) scan->state = TMT_TOML_PLAIN;
}

/* Load key = value lines of the top level and of [c] from tmt.toml / .tmt.toml, with strict key
   validation. The sections of the other TMT tools are skipped; any other section is an error. */
int tmt_config_load_file(tmt_config *cfg, const char *path, char *err, size_t err_cap) {
  struct stat st;
  if (lstat(path, &st) != 0) {
    snprintf(err, err_cap, "cannot stat config '%s'", path);
    return -1;
  }
  if (!S_ISREG(st.st_mode)) {
    snprintf(err, err_cap, "config '%s' must be a regular file (symlinks rejected)", path);
    return -1;
  }
  if (st.st_size > 1024 * 1024) {
    snprintf(err, err_cap, "config '%s' exceeds 1 MiB limit", path);
    return -1;
  }

  size_t len = 0;
  char *buf = tmt_read_file(path, &len);
  if (!buf) { snprintf(err, err_cap, "cannot read config '%s'", path); return -1; }
  if (has_unsafe_control_or_bidi(buf, len)) {
    free(buf);
    snprintf(err, err_cap, "config '%s' contains forbidden control or BiDi characters", path);
    return -1;
  }

  char *line = buf;
  int lineno = 0;
  bool foreign = false; /* in a section of another TMT tool */
  int foreign_at = 0;   /* the line of its header */
  toml_scan scan = { TMT_TOML_PLAIN, 0 };
  while (line && *line) {
    lineno++;
    char *nl = strchr(line, '\n');
    if (nl) *nl = '\0';
    if (foreign && (scan.state != TMT_TOML_PLAIN || scan.depth > 0 || line[strspn(line, " \t\r")] != '[')) {
      skip_foreign_line(&scan, line);
      line = nl ? nl + 1 : NULL;
      continue;
    }
    strip_toml_comment(line);
    trim_ws(line);
    if (line[0] == '[') {
      const uint32_t section = read_section(line);
      if (section == TMT_SECTION_UNKNOWN) {
        snprintf(err, err_cap, "%.300s:%d: unknown section '%.64s': tmtc reads the keys at the top level and in [c], and "
                               "skips [rust], [go], [kotlin], [swift], [python], [ts] and [fstar]", path, lineno, line);
        free(buf);
        return -1;
      }
      foreign = section == TMT_SECTION_FOREIGN;
      foreign_at = lineno;
    }
    if (!*line || line[0] == '[') {
      line = nl ? nl + 1 : NULL;
      continue;
    }
    char *eq = strchr(line, '=');
    if (!eq) {
      snprintf(err, err_cap, "%s:%d: expected key = value", path, lineno);
      free(buf);
      return -1;
    }
    *eq = '\0';
    char *k = line;
    char *v = eq + 1;
    trim_ws(k);
    const char *raw = v;
    while (isspace((unsigned char)*raw)) raw++;
    bool quoted = *raw == '"' || *raw == '\'';
    const char *malformed = take_toml_value(v, strcmp(k, "test_killed_exit") == 0 || strcmp(k, "test_error_exit") == 0);
    if (malformed) {
      snprintf(err, err_cap, "%s:%d: malformed value for '%.64s': %s", path, lineno, k, malformed);
      free(buf);
      return -1;
    }
    bool valid = true;

    if (strcmp(k, "build_cmd") == 0) {
      if (copy_cmd_value(cfg->build_cmd, TMT_CMD_MAX, v, path, lineno, "build_cmd", err, err_cap) != 0) {
        free(buf);
        return -1;
      }
    } else if (strcmp(k, "test_cmd") == 0) {
      if (copy_cmd_value(cfg->test_cmd, sizeof(cfg->test_cmd), v, path, lineno, "test_cmd", err, err_cap) != 0) {
        free(buf);
        return -1;
      }
    } else if (strcmp(k, "test_file_cmd") == 0) {
      if (copy_cmd_value(cfg->test_file_cmd, sizeof(cfg->test_file_cmd), v, path, lineno, "test_file_cmd", err, err_cap) != 0) {
        free(buf);
        return -1;
      }
    } else if (strcmp(k, "proof_cmd") == 0) {
      if (copy_cmd_value(cfg->proof_cmd, sizeof(cfg->proof_cmd), v, path, lineno, k, err, err_cap) != 0) {
        free(buf);
        return -1;
      }
    } else if (strcmp(k, "proof_failure_exit") == 0) {
      if (set_proof_exit(cfg, v, err, err_cap) != 0) {
        free(buf);
        return -1;
      }
    } else if (strcmp(k, "test_killed_exit") == 0) {
      if (add_exit_code_list(cfg->test_killed_exit_mask, &cfg->has_test_killed_exit, v, "test_killed_exit", err, err_cap) != 0) {
        free(buf);
        return -1;
      }
    } else if (strcmp(k, "test_error_exit") == 0) {
      if (add_exit_code_list(cfg->test_error_exit_mask, &cfg->has_test_error_exit, v, "test_error_exit", err, err_cap) != 0) {
        free(buf);
        return -1;
      }
    } else if (strcmp(k, "sanitizer_build_cmd") == 0) {
      if (copy_cmd_value(cfg->sanitizer_build_cmd, sizeof(cfg->sanitizer_build_cmd), v, path, lineno,
                         "sanitizer_build_cmd", err, err_cap) != 0) {
        free(buf);
        return -1;
      }
    } else if (strcmp(k, "sanitizer_baseline_log") == 0) {
      if (take_path(cfg->sanitizer_baseline_log, sizeof(cfg->sanitizer_baseline_log), k, v, err, err_cap) != 0) {
        free(buf);
        return -1;
      }
    } else if (strcmp(k, "sanitizer_test_cmd") == 0) {
      if (copy_cmd_value(cfg->sanitizer_test_cmd, sizeof(cfg->sanitizer_test_cmd), v, path, lineno,
                         "sanitizer_test_cmd", err, err_cap) != 0) {
        free(buf);
        return -1;
      }
    } else if (strcmp(k, "sanitizer_scope") == 0) {
      if (set_sanitizer_scope(cfg, v, "sanitizer_scope in tmt.toml", err, err_cap) != 0) {
        free(buf);
        return -1;
      }
    }
    else if (strcmp(k, "test_files") == 0) {
      if (take_path(cfg->test_files_glob[0], sizeof(cfg->test_files_glob[0]), k, v, err, err_cap) != 0) {
        free(buf);
        return -1;
      }
      cfg->test_files_count = v[0] ? 1 : 0;
    }
    else if (strcmp(k, "include") == 0) {
      if (!v[0]) {
        snprintf(err, err_cap, "%s:%d: include pattern must not be empty", path, lineno);
        free(buf);
        return -1;
      }
      if (cfg->include_count >= TMT_INCLUDE_MAX) {
        snprintf(err, err_cap, "%s:%d: too many include patterns (maximum %d)", path, lineno, TMT_INCLUDE_MAX);
        free(buf);
        return -1;
      }
      snprintf(cfg->include_globs[cfg->include_count++], 256, "%s", v);
    }
    else if (strcmp(k, "exclude") == 0) {
      if (cfg->exclude_count >= TMT_EXCLUDE_MAX) {
        snprintf(err, err_cap, "%s:%d: too many exclude patterns (maximum %d)", path, lineno, TMT_EXCLUDE_MAX);
        free(buf);
        return -1;
      }
      snprintf(cfg->exclude_globs[cfg->exclude_count++], 256, "%s", v);
    }
    else if (strcmp(k, "parse_arg") == 0) {
      char where[600];
      snprintf(where, sizeof(where), "%s:%d: ", path, lineno);
      if (add_parse_arg(cfg, v, where, err, err_cap) != 0) {
        free(buf);
        return -1;
      }
    }
    else if (strcmp(k, "clone_include") == 0) {
      char where[600];
      snprintf(where, sizeof(where), "%s:%d: ", path, lineno);
      if (add_clone_include(cfg, v, where, err, err_cap) != 0) {
        free(buf);
        return -1;
      }
    }
    else if (strcmp(k, "clone_exclude") == 0) {
      char where[600];
      snprintf(where, sizeof(where), "%s:%d: ", path, lineno);
      if (add_clone_exclude(cfg, v, where, err, err_cap) != 0) {
        free(buf);
        return -1;
      }
    }
    else if (strcmp(k, "jobs") == 0) valid = parse_jobs(v, &cfg->jobs);
    else if (strcmp(k, "timeout") == 0) valid = parse_nonneg_double_strict(v, &cfg->timeout_sec);
    else if (strcmp(k, "baseline_timeout") == 0) {
      valid = parse_nonneg_double_strict(v, &cfg->baseline_timeout_sec);
      cfg->baseline_timeout_source = "baseline_timeout in tmt.toml";
    } else if (strcmp(k, "sanitizer_baseline_timeout") == 0) {
      if (set_sanitizer_baseline_timeout(cfg, v, "sanitizer_baseline_timeout in tmt.toml", err, err_cap) != 0) {
        free(buf);
        return -1;
      }
    }
    else if (strcmp(k, "build_timeout") == 0) valid = parse_nonneg_double_strict(v, &cfg->build_timeout_sec);
    else if (strcmp(k, "kill_grace") == 0) valid = parse_nonneg_double_strict(v, &cfg->kill_grace_sec);
    else if (strcmp(k, "min_score") == 0) {
      if (set_min_score(cfg, v, "min_score", err, err_cap) != 0) {
        free(buf);
        return -1;
      }
    }
    else if (strcmp(k, "fail_on_gaps") == 0) valid = !quoted && parse_bool_strict(v, &cfg->fail_on_gaps);
    else if (strcmp(k, "deterministic") == 0) valid = parse_bool_strict(v, &cfg->deterministic);
    else if (strcmp(k, "timeout_as_killed") == 0) valid = parse_bool_strict(v, &cfg->timeout_as_killed);
    else if (strcmp(k, "network") == 0) valid = parse_network(v, &cfg->network_none);
    else if (strcmp(k, "isolate_tmpdir") == 0) {
      bool isolate;
      valid = parse_bool_strict(v, &isolate);
      if (valid) cfg->shared_tmpdir = !isolate;
    }
    else if (strcmp(k, "restore_outputs") == 0) valid = parse_bool_strict(v, &cfg->restore_outputs);
    else if (strcmp(k, "keep_instrumented_outputs") == 0) valid = parse_bool_strict(v, &cfg->keep_instrumented_outputs);
    else if (strcmp(k, "clone_preflight") == 0) valid = parse_bool_strict(v, &cfg->clone_preflight);
    else if (strcmp(k, "source_only") == 0) valid = parse_bool_strict(v, &cfg->source_only);
    else if (strcmp(k, "profile") == 0) {
      cfg->profile_explicit = true;
      if (strcmp(v, "full") == 0) cfg->profile = TMT_PROFILE_FULL;
      else if (strcmp(v, "source-only") == 0) cfg->profile = TMT_PROFILE_SOURCE_ONLY;
      else if (strcmp(v, "conventional") == 0) cfg->profile = TMT_PROFILE_CONVENTIONAL;
      else if (strcmp(v, "logic") == 0) cfg->profile = TMT_PROFILE_LOGIC;
      else if (strcmp(v, "targeted") == 0) cfg->profile = TMT_PROFILE_TARGETED;
      else valid = false;
    } else {
      snprintf(err, err_cap, "%s:%d: unknown config key '%s'", path, lineno, k);
      free(buf);
      return -1;
    }
    if (!valid) {
      snprintf(err, err_cap, "%s:%d: invalid value '%s' for %s", path, lineno, v, k);
      free(buf);
      return -1;
    }
    line = nl ? nl + 1 : NULL;
  }
  free(buf);
  if (foreign && (scan.state != TMT_TOML_PLAIN || scan.depth > 0)) {
    /* What follows, a [c] among it, was skipped as part of that value */
    snprintf(err, err_cap, "%.300s:%d: a string or an array in this section is not closed", path, foreign_at);
    return -1;
  }
  return 0;
}

int tmt_config_autodiscover(tmt_config *cfg, char *err, size_t err_cap) {
  if (cfg->no_config) return 0;
  if (cfg->config_path[0]) {
    return tmt_config_load_file(cfg, cfg->config_path, err, err_cap);
  }
  const char *names[] = { "tmt.toml", ".tmt.toml", ".config/tmt.toml" };
  char found[512] = {0};
  int count = 0;
  for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
    char p[1024];
    snprintf(p, sizeof(p), "%s/%s", cfg->project_dir, names[i]);
    struct stat st;
    if (lstat(p, &st) == 0) {
      snprintf(found, sizeof(found), "%s", p);
      count++;
    }
  }
  if (count > 1) {
    snprintf(err, err_cap, "multiple config files found in '%s'; specify --config", cfg->project_dir);
    return -1;
  }
  if (count == 1) {
    memcpy(cfg->config_path, found, sizeof(found));
    return tmt_config_load_file(cfg, cfg->config_path, err, err_cap);
  }
  return 0;
}

static int parse_format(const char *s) {
  if (strcmp(s, "text") == 0) return TMT_FMT_TEXT;
  if (strcmp(s, "json") == 0) return TMT_FMT_JSON;
  if (strcmp(s, "jsonl") == 0) return TMT_FMT_JSONL;
  if (strcmp(s, "sarif") == 0) return TMT_FMT_SARIF;
  if (strcmp(s, "markdown") == 0) return TMT_FMT_MARKDOWN;
  if (strcmp(s, "html") == 0) return TMT_FMT_HTML;
  return -1;
}

/* An option the other TMT tools have that tmtc accepts but does nothing with: main says so */
static void note_noop_option(tmt_config *cfg, const char *opt) {
  size_t len = strlen(cfg->noop_options);
  if (strstr(cfg->noop_options, opt)) return;
  snprintf(cfg->noop_options + len, sizeof(cfg->noop_options) - len, "%s%s", len ? ", " : "", opt);
}

/* Long options that take a value; `--name=value` is accepted for exactly these (split at the
 * first `=`, so the value may itself contain `=` or start with `-`). Keep in sync with the
 * branches of parse_split_args below; tests/cli_long_option_equals.py checks every entry. */
static const char *value_flags[] = {
  "--dir", "--work-dir", "--config",
  "--build-cmd", "--build-cmd-file", "--test-cmd", "--test-file-cmd", "--test-files",
  "--include", "--exclude", "--lines", "--since", "--parse-arg", "--clone-exclude", "--clone-include",
  "--mutators", "--rule", "--exclude-rule", "--candidate", "--candidates-from",
  "--audit", "--sanitizer-build-cmd", "--sanitizer-test-cmd", "--sanitizer-baseline-log",
  "--proof-cmd", "--proof-failure-exit", "--test-killed-exit", "--test-error-exit", "--sanitizer-scope", "--sanitizer-jobs", "--jobs", "--timeout", "--baseline-timeout", "--sanitizer-baseline-timeout", "--build-timeout",
  "--kill-grace", "--timeout-recheck", "--after-abnormal-exit", "--after-failed-trial", "--network",
  "--shard", "--checkpoint", "--baseline", "--write-baseline",
  "--skip-killed-from", "--sample-prior-killed",
  "--format", "--out", "--json-out", "--jsonl-out", "--sarif-out", "--markdown-out", "--html-out",
  "--emit-todos", "--from", "--min-score",
  NULL
};

static bool is_value_flag(const char *s, size_t len) {
  for (int i = 0; value_flags[i]; i++) {
    if (strlen(value_flags[i]) == len && strncmp(s, value_flags[i], len) == 0) return true;
  }
  return false;
}

static int parse_split_args(int argc, char **argv, tmt_config *cfg, char *err, size_t err_cap);

int tmt_cli_parse(int argc, char **argv, tmt_config *cfg, char *err, size_t err_cap) {
  if (argc < 1) return parse_split_args(argc, argv, cfg, err, err_cap);
  /* Each `--name=value` becomes two arguments, so the array grows to at most 2 * argc. The
   * names are copied; the values point into the caller's strings. The parser copies everything
   * it keeps into cfg, so both are released before returning. */
  char **split = calloc((size_t)argc * 2U + 1U, sizeof(*split));
  char **names = calloc((size_t)argc + 1U, sizeof(*names));
  if (!split || !names) {
    free(split);
    free(names);
    snprintf(err, err_cap, "out of memory");
    return -1;
  }
  int n = 0, named = 0, rc = 0;
  split[n++] = argv[0];
  bool value_next = false; /* the previous argument was a value option written as two words */
  for (int i = 1; i < argc; i++) {
    const char *a = argv[i];
    const char *eq = strncmp(a, "--", 2) == 0 ? strchr(a, '=') : NULL;
    /* The word after `--build-cmd` and the like is its value even when it looks like `--x=y`. */
    if (!value_next && strncmp(a, "-j", 2) == 0 && a[2] && strspn(a + 2, "0123456789") == strlen(a + 2)) {
      split[n++] = "-j";
      split[n++] = argv[i] + 2;
      continue;
    }
    if (value_next || !eq) {
      value_next = !value_next && (is_value_flag(a, strlen(a)) || strcmp(a, "-j") == 0);
      split[n++] = argv[i];
      continue;
    }
    const size_t len = (size_t)(eq - a);
    if (!is_value_flag(a, len)) {
      /* Left whole: the parser reports it where it stands, after any --help before it */
      split[n++] = argv[i];
      continue;
    }
    char *name = strndup(a, len);
    if (!name) { snprintf(err, err_cap, "out of memory"); rc = -1; break; }
    names[named++] = name;
    split[n++] = name;
    split[n++] = (char *)(eq + 1);
  }
  if (rc == 0) rc = parse_split_args(n, split, cfg, err, err_cap);
  for (int k = 0; k < named; k++) free(names[k]);
  free(names);
  free(split);
  return rc;
}

/* The path a file has once written, symbolic links followed; what does not exist yet is taken as it is
   spelled (the build may make the directory). False when it does not fit or its links go round */
bool resolve_output(const char *path, char *out) {
  char rest[PATH_MAX], next[PATH_MAX], target[PATH_MAX];
  int links = 0;
  if (strlen(path) >= sizeof(rest)) return false;
  memcpy(rest, path, strlen(path) + 1);
  out[0] = '\0';
  if (path[0] != '/' && !realpath(".", out)) return false;
  while (rest[0]) {
    const char *part = rest + strspn(rest, "/");
    const size_t len = strcspn(part, "/");
    const size_t at = strlen(out) == 1 ? 0 : strlen(out); /* "/" ends no name */
    char *slash = strrchr(out, '/');
    bool followed = false;
    if (len == 2 && memcmp(part, "..", 2) == 0) {
      if (slash) *slash = '\0';
    } else if (len > 0 && !(len == 1 && part[0] == '.')) {
      if (at + 1 + len >= PATH_MAX) return false;
      out[at] = '/';
      memcpy(out + at + 1, part, len);
      out[at + 1 + len] = '\0';
      const ssize_t n = readlink(out, target, sizeof(target) - 1);
      if (n > 0) {
        if (++links > 40) return false;
        target[n] = '\0';
        out[target[0] == '/' ? 0 : at] = '\0';
        followed = true;
      }
    }
    const int n = snprintf(next, sizeof(next), "%s%s", followed ? target : "", part + len);
    if (n < 0 || (size_t)n >= sizeof(next)) return false;
    memcpy(rest, next, (size_t)n + 1);
  }
  return true;
}

/* Whether writing one path writes the other. What cannot be told apart counts; a device or a pipe
   (/dev/null) does not */
static bool same_output(const char *a, const char *b) {
  struct stat sa, sb;
  const bool have_a = stat(a, &sa) == 0, have_b = stat(b, &sb) == 0;
  if ((have_a && !S_ISREG(sa.st_mode)) || (have_b && !S_ISREG(sb.st_mode))) return false;
  if (have_a && have_b) return sa.st_dev == sb.st_dev && sa.st_ino == sb.st_ino; /* hard links too */
  char ra[PATH_MAX], rb[PATH_MAX];
  if (!resolve_output(a, ra) || !resolve_output(b, rb)) return true;
#ifdef __APPLE__
  return strcasecmp(ra, rb) == 0; /* most volumes of macOS take A.tsv for a.tsv */
#else
  return strcmp(ra, rb) == 0;
#endif
}

/* Every file a run writes, and the baseline it reads, is a file of its own: the one written last would
   replace the others, a baseline among them */
int tmt_config_check_outputs(const tmt_config *cfg, char *err, size_t err_cap) {
  const bool baseline = strcmp(cfg->subcommand, "baseline") == 0;
  const struct { const char *option, *path; } files[] = {
    { "--baseline", cfg->baseline_path }, { baseline ? "baseline --out" : "--write-baseline", cfg->write_baseline_path },
    { "--sanitizer-baseline-log", cfg->sanitizer_baseline_log },
    { "--checkpoint", cfg->checkpoint_path }, { "--out", cfg->out_path }, { "--json-out", cfg->json_out },
    { "--jsonl-out", cfg->jsonl_out }, { "--sarif-out", cfg->sarif_out }, { "--markdown-out", cfg->markdown_out },
    { "--html-out", cfg->html_out }, { "--emit-todos", cfg->emit_todos_path },
  };
  for (size_t i = 0; i < sizeof(files) / sizeof(files[0]); i++) {
    for (size_t k = i + 1; k < sizeof(files) / sizeof(files[0]) && files[i].path[0]; k++) {
      if (i == 0 && k == 1) continue; /* --baseline f --write-baseline f brings one file up to date */
      if (!files[k].path[0] || !same_output(files[i].path, files[k].path)) continue;
      char clean[300];
      tmt_sanitize_terminal(files[k].path, clean, sizeof(clean));
      snprintf(err, err_cap, "%s and %s name the same file '%s'", files[i].option, files[k].option, clean);
      return -1;
    }
    if (i == 0 || !files[i].path[0]) continue; /* --baseline is read-only */
    bool config = !cfg->no_config && cfg->config_path[0] && same_output(files[i].path, cfg->config_path);
    int target = config ? 0 : tmt_output_is_target(cfg, files[i].path);
    if (target < 0) {
      snprintf(err, err_cap, "cannot check %s against target files", files[i].option);
      return -1;
    }
    if (config || target) {
      char clean[300];
      tmt_sanitize_terminal(files[i].path, clean, sizeof(clean));
      snprintf(err, err_cap, "%s and %s name the same file '%s'", files[i].option,
               config ? "the loaded configuration" : "a target source", clean);
      return -1;
    }
  }
  return 0;
}

/* The baseline subcommand: an analyze run whose --out names the baseline to write, and which recording
   the gaps does not fail */
static int use_baseline_command(tmt_config *cfg, bool gap_gate_given, char *err, size_t err_cap) {
  if (!cfg->out_path[0]) {
    snprintf(err, err_cap, "baseline requires --out <FILE>, the baseline to write");
    return -1;
  }
  const char *with = cfg->write_baseline_path[0] ? "--write-baseline (--out names the file)"
                     : cfg->baseline_path[0]     ? "--baseline (it records every gap)"
                     : cfg->report_only          ? "--report-only (which judges no mutant)"
                                                 : NULL;
  if (with) {
    snprintf(err, err_cap, "baseline cannot be combined with %s", with);
    return -1;
  }
  memcpy(cfg->write_baseline_path, cfg->out_path, sizeof(cfg->write_baseline_path));
  cfg->out_path[0] = '\0';
  if (!gap_gate_given) cfg->fail_on_gaps = false;
  return 0;
}

static int parse_split_args(int argc, char **argv, tmt_config *cfg, char *err, size_t err_cap) {
  int i = 1;
  bool cli_test_files = false, cli_has_include = false, cli_has_killed_exit = false, cli_has_error_exit = false, cli_has_gap_gate = false;
  if (i < argc && argv[i][0] != '-') {
    if (strcmp(argv[i], "analyze") == 0 || strcmp(argv[i], "list") == 0 ||
        strcmp(argv[i], "explain") == 0 || strcmp(argv[i], "baseline") == 0 ||
        strcmp(argv[i], "version") == 0 || strcmp(argv[i], "help") == 0) {
      snprintf(cfg->subcommand, sizeof(cfg->subcommand), "%s", argv[i]);
      i++;
    }
  }

  for (; i < argc; i++) {
    const char *a = argv[i];
    if (strcmp(a, "--help") == 0 || strcmp(a, "-h") == 0) {
      snprintf(cfg->subcommand, sizeof(cfg->subcommand), "help");
      return 0;
    } else if (strcmp(a, "--version") == 0) {
      snprintf(cfg->subcommand, sizeof(cfg->subcommand), "version");
      return 0;
    } else if (strcmp(a, "--list-rules") == 0) {
      snprintf(cfg->subcommand, sizeof(cfg->subcommand), "list-rules");
      return 0;
    } else if (strcmp(a, "--list") == 0) {
      if (strcmp(cfg->subcommand, "baseline") == 0 || strcmp(cfg->subcommand, "explain") == 0) {
        snprintf(err, err_cap, "--list cannot be combined with the %s command", cfg->subcommand);
        return -1;
      }
      snprintf(cfg->subcommand, sizeof(cfg->subcommand), "list");
    } else if (strcmp(a, "--dir") == 0 && i + 1 < argc) {
      snprintf(cfg->project_dir, sizeof(cfg->project_dir), "%s", argv[++i]);
    } else if (strcmp(a, "--work-dir") == 0 && i + 1 < argc) {
      snprintf(cfg->work_dir, sizeof(cfg->work_dir), "%s", argv[++i]);
    } else if (strcmp(a, "--config") == 0 && i + 1 < argc) {
      snprintf(cfg->config_path, sizeof(cfg->config_path), "%s", argv[++i]);
    } else if (strcmp(a, "--no-config") == 0) {
      cfg->no_config = true;
    } else if (strcmp(a, "--proof-cmd") == 0 || strcmp(a, "--proof-failure-exit") == 0) {
      if (i + 1 >= argc || is_known_flag(argv[i + 1])) {
        snprintf(err, err_cap, "%s requires a value", a);
        return -1;
      }
      const char *value = argv[++i];
      if (strcmp(a, "--proof-cmd") == 0) {
        if (copy_cmd_value(cfg->proof_cmd, sizeof(cfg->proof_cmd), value, NULL, 0, a, err, err_cap) != 0) return -1;
      } else if (set_proof_exit(cfg, value, err, err_cap) != 0) return -1;
    } else if (strcmp(a, "--build-cmd-file") == 0) {
      if (i + 1 >= argc || is_known_flag(argv[i + 1])) {
        snprintf(err, err_cap, "--build-cmd-file requires a path");
        return -1;
      }
      cfg->build_cmd_file = argv[++i];
    } else if (strcmp(a, "--build-cmd") == 0) {
      cfg->build_cmd_file = NULL;
      if (i + 1 >= argc || is_known_flag(argv[i + 1])) {
        snprintf(err, err_cap, "--build-cmd requires a command string");
        return -1;
      }
      if (copy_cmd_value(cfg->build_cmd, TMT_CMD_MAX, argv[++i], NULL, 0, "--build-cmd", err, err_cap) != 0) {
        return -1;
      }
    } else if (strcmp(a, "--sanitizer-build-cmd") == 0 || strcmp(a, "--sanitizer-test-cmd") == 0) {
      bool is_build = strcmp(a, "--sanitizer-build-cmd") == 0;
      if (i + 1 >= argc || is_known_flag(argv[i + 1])) {
        snprintf(err, err_cap, "%s requires a command string", a);
        return -1;
      }
      char *dst = is_build ? cfg->sanitizer_build_cmd : cfg->sanitizer_test_cmd;
      if (copy_cmd_value(dst, TMT_CMD_MAX, argv[++i], NULL, 0, a, err, err_cap) != 0) return -1;
    } else if (strcmp(a, "--test-cmd") == 0) {
      if (i + 1 >= argc || is_known_flag(argv[i + 1])) {
        snprintf(err, err_cap, "--test-cmd requires a command string");
        return -1;
      }
      if (copy_cmd_value(cfg->test_cmd, sizeof(cfg->test_cmd), argv[++i], NULL, 0, "--test-cmd", err, err_cap) != 0) {
        return -1;
      }
    } else if (strcmp(a, "--test-file-cmd") == 0) {
      if (i + 1 >= argc || is_known_flag(argv[i + 1])) {
        snprintf(err, err_cap, "--test-file-cmd requires a command string");
        return -1;
      }
      if (copy_cmd_value(cfg->test_file_cmd, sizeof(cfg->test_file_cmd), argv[++i], NULL, 0, "--test-file-cmd", err, err_cap) != 0) {
        return -1;
      }
    } else if (strcmp(a, "--test-files") == 0 && i + 1 < argc) {
      if (!cli_test_files) cfg->test_files_count = 0;
      cli_test_files = true;
      if (cfg->test_files_count == TMT_INCLUDE_MAX) {
        snprintf(err, err_cap, "too many --test-files patterns (maximum %d)", TMT_INCLUDE_MAX);
        return -1;
      }
      if (take_path(cfg->test_files_glob[cfg->test_files_count++], sizeof(cfg->test_files_glob[0]),
                    a, argv[++i], err, err_cap) != 0) return -1;
    } else if (strcmp(a, "--include") == 0) {
      if (i + 1 >= argc) {
        snprintf(err, err_cap, "--include requires a non-empty path or glob");
        return -1;
      }
      const char *val = argv[++i];
      if (!val[0] || val[0] == '-') {
        snprintf(err, err_cap, "--include requires a non-empty path or glob (got '%s'; prefix './' for leading '-')", val);
        return -1;
      }
      if (!cli_has_include) {
        cfg->include_count = 0;
        cli_has_include = true;
      }
      if (cfg->include_count >= TMT_INCLUDE_MAX) {
        snprintf(err, err_cap, "too many include patterns (maximum %d)", TMT_INCLUDE_MAX);
        return -1;
      }
      snprintf(cfg->include_globs[cfg->include_count++], 256, "%s", val);
    } else if (strcmp(a, "--parse-arg") == 0) {
      /* The value usually starts with '-' (e.g. -Iinclude), so it is taken verbatim */
      if (i + 1 >= argc) {
        snprintf(err, err_cap, "--parse-arg requires a value");
        return -1;
      }
      if (add_parse_arg(cfg, argv[++i], "--parse-arg: ", err, err_cap) != 0) return -1;
    } else if (strcmp(a, "--clone-include") == 0) {
      if (i + 1 >= argc) {
        snprintf(err, err_cap, "--clone-include requires a value");
        return -1;
      }
      if (add_clone_include(cfg, argv[++i], "--clone-include: ", err, err_cap) != 0) return -1;
    } else if (strcmp(a, "--clone-exclude") == 0) {
      if (i + 1 >= argc) {
        snprintf(err, err_cap, "--clone-exclude requires a value");
        return -1;
      }
      if (add_clone_exclude(cfg, argv[++i], "--clone-exclude: ", err, err_cap) != 0) return -1;
    } else if (strcmp(a, "--exclude") == 0 && i + 1 < argc) {
      if (cfg->exclude_count >= TMT_EXCLUDE_MAX) {
        snprintf(err, err_cap, "too many --exclude patterns (maximum %d)", TMT_EXCLUDE_MAX);
        return -1;
      }
      snprintf(cfg->exclude_globs[cfg->exclude_count++], 256, "%s", argv[++i]);
    } else if (strcmp(a, "--lines") == 0 && i + 1 < argc) {
      const char *spec = argv[++i];
      if (cfg->line_range_count >= TMT_LINE_RANGE_MAX) {
        snprintf(err, err_cap, "too many --lines ranges (maximum %d); join neighbouring lines into one range",
                 TMT_LINE_RANGE_MAX);
        return -1;
      }
      if (!parse_line_range(spec, &cfg->line_ranges[cfg->line_range_count])) {
        snprintf(err, err_cap, "invalid --lines '%s' (expected PATH:FIRST[-LAST])", spec);
        return -1;
      }
      cfg->line_range_count++;
    } else if (strcmp(a, "--since") == 0 && i + 1 < argc) {
      snprintf(cfg->since_rev, sizeof(cfg->since_rev), "%s", argv[++i]);
    } else if (strcmp(a, "--undo-changes") == 0) {
      cfg->undo_changes = true;
    } else if (strcmp(a, "--no-weakened-tests") == 0) {
      note_noop_option(cfg, a);
      cfg->no_weakened_tests = true;
    } else if (strcmp(a, "--include-headers") == 0) {
      cfg->include_headers = true;
    } else if (strcmp(a, "--mutators") == 0 && i + 1 < argc) {
      const char *v = argv[++i];
      if (strcmp(v, "targeted") == 0) { cfg->profile = TMT_PROFILE_TARGETED; cfg->profile_explicit = true; }
      else if (strcmp(v, "full") == 0) { cfg->profile = TMT_PROFILE_FULL; cfg->profile_explicit = true; }
      else if (strcmp(v, "conventional") == 0) { cfg->profile = TMT_PROFILE_CONVENTIONAL; cfg->profile_explicit = true; }
      else if (strcmp(v, "source-only") == 0) { cfg->source_only = true; }
      else if (strcmp(v, "logic") == 0) { cfg->profile = TMT_PROFILE_LOGIC; cfg->profile_explicit = true; }
      else { snprintf(err, err_cap, "unknown --mutators profile '%s'", v); return -1; }
    } else if (strcmp(a, "--full") == 0) {
      cfg->profile = TMT_PROFILE_FULL;
      cfg->profile_explicit = true;
    } else if (strcmp(a, "--conventional") == 0) {
      cfg->profile = TMT_PROFILE_CONVENTIONAL;
      cfg->profile_explicit = true;
    } else if (strcmp(a, "--clone-preflight") == 0) {
      cfg->clone_preflight = true;
    } else if (strcmp(a, "--source-only") == 0) {
      cfg->source_only = true;
    } else if ((strcmp(a, "--rule") == 0 || strcmp(a, "--exclude-rule") == 0) && i + 1 < argc) {
      /* A rule name --list-rules prints; one misspelt would leave out every mutant, or none */
      bool only = strcmp(a, "--rule") == 0;
      const char *v = argv[++i];
      /* Expand the comparison family once so listing, instrumentation and replay use the same names. */
      bool comparisons = strcmp(v, "comparison-*") == 0;
      if (!comparisons && tmt_rule_from_name(v) == 0) {
        snprintf(err, err_cap, "unknown rule '%.64s' for %s (--list-rules prints them)", v, a);
        return -1;
      }
      int *count = only ? &cfg->only_rule_count : &cfg->exclude_rule_count;
      for (uint32_t rule = 1; rule <= TMT_RULE_LAST; rule++) {
        const char *name = comparisons ? tmt_rule_name(rule) : v;
        if (comparisons && strncmp(name, "comparison-", 11) != 0) continue;
        if (*count >= 16) {
          snprintf(err, err_cap, "too many %s values (maximum 16)", a);
          return -1;
        }
        snprintf(only ? cfg->only_rules[*count] : cfg->exclude_rules[*count], 64, "%s", name);
        (*count)++;
        if (!comparisons) break;
      }
    } else if (strcmp(a, "--candidate") == 0 && i + 1 < argc) {
      if (tmt_candidate_add(cfg, argv[++i], err, err_cap) != 0) return -1;
    } else if (strcmp(a, "--candidates-from") == 0) {
      if (i + 1 >= argc || is_known_flag(argv[i + 1])) {
        snprintf(err, err_cap, "--candidates-from requires a path");
        return -1;
      }
      if (cfg->candidates_from) {
        snprintf(err, err_cap, "--candidates-from can be given once; join the lists into one file");
        return -1;
      }
      cfg->candidates_from = argv[++i];
    } else if (strcmp(a, "--deterministic") == 0) {
      cfg->deterministic = true;
    } else if (strcmp(a, "--verify-survivors") == 0) {
      cfg->verify_survivors = true;
    } else if (strcmp(a, "--verify-unreached") == 0) {
      cfg->verify_unreached = true;
    } else if (strcmp(a, "--audit") == 0 && i + 1 < argc) {
      if (!parse_int_range_strict(argv[++i], 0, 100000, &cfg->audit_count)) {
        snprintf(err, err_cap, "--audit requires an integer from 0 to 100000");
        return -1;
      }
    } else if (strcmp(a, "--audit-ignores") == 0) {
      note_noop_option(cfg, a);
      cfg->audit_ignores = true;
    } else if ((strcmp(a, "-j") == 0 || strcmp(a, "--jobs") == 0) && i + 1 < argc) {
      if (!parse_jobs(argv[++i], &cfg->jobs)) {
        snprintf(err, err_cap, "%s requires auto or an integer from 1 to 64", a);
        return -1;
      }
    } else if (strcmp(a, "--sanitizer-scope") == 0 && i + 1 < argc) {
      if (set_sanitizer_scope(cfg, argv[++i], "--sanitizer-scope", err, err_cap) != 0) return -1;
    } else if (strcmp(a, "--test-killed-exit") == 0 && i + 1 < argc) {
      /* The first one replaces the codes of tmt.toml; the ones after it add to it */
      if (!cli_has_killed_exit) memset(cfg->test_killed_exit_mask, 0, sizeof(cfg->test_killed_exit_mask));
      cli_has_killed_exit = true;
      if (add_exit_code_list(cfg->test_killed_exit_mask, &cfg->has_test_killed_exit, argv[++i], "--test-killed-exit", err, err_cap) != 0) return -1;
    } else if (strcmp(a, "--test-error-exit") == 0 && i + 1 < argc) {
      if (!cli_has_error_exit) memset(cfg->test_error_exit_mask, 0, sizeof(cfg->test_error_exit_mask));
      cli_has_error_exit = true;
      if (add_exit_code_list(cfg->test_error_exit_mask, &cfg->has_test_error_exit, argv[++i], "--test-error-exit", err, err_cap) != 0) return -1;
    } else if (strcmp(a, "--sanitizer-jobs") == 0 && i + 1 < argc) {
      const char *value = argv[++i];
      char *end;
      long n = strtol(value, &end, 10);
      if (*end || n < 1 || n > 64) {
        snprintf(err, err_cap, "--sanitizer-jobs requires an integer from 1 to 64");
        return -1;
      }
      cfg->sanitizer_jobs = (int)n;
    } else if (strcmp(a, "--no-test-files") == 0) {
      cfg->test_files_count = 0;
      cfg->test_files_glob[0][0] = 0;
    } else if (strcmp(a, "--fail-on-parse-error") == 0) {
      cfg->fail_on_parse_error = true;
    } else if (strcmp(a, "--timeout") == 0 && i + 1 < argc) {
      if (!parse_nonneg_double_strict(argv[++i], &cfg->timeout_sec)) {
        snprintf(err, err_cap, "%s expects nonnegative finite seconds", a);
        return -1;
      }
    } else if (strcmp(a, "--baseline-timeout") == 0 && i + 1 < argc) {
      if (!parse_nonneg_double_strict(argv[++i], &cfg->baseline_timeout_sec)) {
        snprintf(err, err_cap, "%s expects nonnegative finite seconds", a);
        return -1;
      }
      cfg->baseline_timeout_source = "--baseline-timeout";
    } else if (strcmp(a, "--sanitizer-baseline-timeout") == 0 && i + 1 < argc) {
      if (set_sanitizer_baseline_timeout(cfg, argv[++i], "--sanitizer-baseline-timeout", err, err_cap) != 0) return -1;
    } else if (strcmp(a, "--build-timeout") == 0 && i + 1 < argc) {
      if (!parse_nonneg_double_strict(argv[++i], &cfg->build_timeout_sec)) {
        snprintf(err, err_cap, "%s expects nonnegative finite seconds", a);
        return -1;
      }
    } else if (strcmp(a, "--kill-grace") == 0 && i + 1 < argc) {
      if (!parse_nonneg_double_strict(argv[++i], &cfg->kill_grace_sec)) {
        snprintf(err, err_cap, "%s expects nonnegative finite seconds", a);
        return -1;
      }
    } else if (strcmp(a, "--timeout-as-killed") == 0) {
      cfg->timeout_as_killed = true;
    } else if (strcmp(a, "--timeout-recheck") == 0 && i + 1 < argc) {
      note_noop_option(cfg, a);
      const char *v = argv[++i];
      if (strcmp(v, "serial") == 0) cfg->timeout_recheck_serial = true;
      else if (strcmp(v, "none") == 0) cfg->timeout_recheck_serial = false;
      else { snprintf(err, err_cap, "invalid --timeout-recheck '%s'", v); return -1; }
    } else if (strcmp(a, "--after-abnormal-exit") == 0 && i + 1 < argc) {
      note_noop_option(cfg, a);
      snprintf(cfg->after_abnormal_exit, sizeof(cfg->after_abnormal_exit), "%s", argv[++i]);
    } else if (strcmp(a, "--after-failed-trial") == 0 && i + 1 < argc) {
      note_noop_option(cfg, a);
      snprintf(cfg->after_failed_trial, sizeof(cfg->after_failed_trial), "%s", argv[++i]);
    } else if (strcmp(a, "--network") == 0 && i + 1 < argc) {
      const char *v = argv[++i];
      if (!parse_network(v, &cfg->network_none)) {
        snprintf(err, err_cap, "invalid --network '%s' (expected inherit|none)", v);
        return -1;
      }
    } else if (strcmp(a, "--shared-tmpdir") == 0) {
      cfg->shared_tmpdir = true;
    } else if (strcmp(a, "--keep-instrumented-outputs") == 0) {
      cfg->keep_instrumented_outputs = true;
    } else if (strcmp(a, "--restore-outputs") == 0) {
      cfg->restore_outputs = true;
    } else if (strcmp(a, "--allow-concurrent-runs") == 0) {
      cfg->allow_concurrent_runs = true;
    } else if (strcmp(a, "--shard") == 0 && i + 1 < argc) {
      if (!parse_shard(argv[++i], &cfg->shard_index, &cfg->shard_count)) {
        snprintf(err, err_cap, "invalid --shard (expected INDEX/COUNT)");
        return -1;
      }
    } else if (strcmp(a, "--checkpoint") == 0) {
      if (take_path(cfg->checkpoint_path, sizeof(cfg->checkpoint_path), a, i + 1 < argc ? argv[++i] : NULL, err, err_cap) != 0) return -1;
    } else if (strcmp(a, "--checkpoint-reset-on-mismatch") == 0) {
      cfg->checkpoint_reset_on_mismatch = true;
    } else if (strcmp(a, "--report-only") == 0) {
      cfg->report_only = true;
    } else if (strcmp(a, "--baseline") == 0) {
      if (take_path(cfg->baseline_path, sizeof(cfg->baseline_path), a, i + 1 < argc ? argv[++i] : NULL, err, err_cap) != 0) return -1;
    } else if (strcmp(a, "--write-baseline") == 0) {
      if (take_path(cfg->write_baseline_path, sizeof(cfg->write_baseline_path), a, i + 1 < argc ? argv[++i] : NULL, err, err_cap) != 0) return -1;
    } else if (strcmp(a, "--replace-baseline") == 0) {
      cfg->replace_baseline = true;
    } else if (strcmp(a, "--skip-killed-from") == 0 && i + 1 < argc) {
      if (take_path(cfg->skip_killed_from, sizeof(cfg->skip_killed_from), a, argv[++i], err, err_cap) != 0) return -1;
    } else if (strcmp(a, "--sample-prior-killed") == 0 && i + 1 < argc) {
      note_noop_option(cfg, a);
      cfg->sample_prior_killed = atoi(argv[++i]);
    } else if (strcmp(a, "--format") == 0 && i + 1 < argc) {
      int f = parse_format(argv[++i]);
      if (f < 0) { snprintf(err, err_cap, "unknown --format '%s'", argv[i]); return -1; }
      cfg->format = f;
    } else if (strcmp(a, "--out") == 0) {
      if (take_path(cfg->out_path, sizeof(cfg->out_path), a, i + 1 < argc ? argv[++i] : NULL, err, err_cap) != 0) return -1;
    } else if (strcmp(a, "--sanitizer-baseline-log") == 0) {
      if (take_path(cfg->sanitizer_baseline_log, sizeof(cfg->sanitizer_baseline_log), a,
                    i + 1 < argc ? argv[++i] : NULL, err, err_cap) != 0) return -1;
    } else if (strcmp(a, "--json-out") == 0) {
      if (take_path(cfg->json_out, sizeof(cfg->json_out), a, i + 1 < argc ? argv[++i] : NULL, err, err_cap) != 0) return -1;
    } else if (strcmp(a, "--jsonl-out") == 0) {
      if (take_path(cfg->jsonl_out, sizeof(cfg->jsonl_out), a, i + 1 < argc ? argv[++i] : NULL, err, err_cap) != 0) return -1;
    } else if (strcmp(a, "--sarif-out") == 0) {
      if (take_path(cfg->sarif_out, sizeof(cfg->sarif_out), a, i + 1 < argc ? argv[++i] : NULL, err, err_cap) != 0) return -1;
    } else if (strcmp(a, "--markdown-out") == 0) {
      if (take_path(cfg->markdown_out, sizeof(cfg->markdown_out), a, i + 1 < argc ? argv[++i] : NULL, err, err_cap) != 0) return -1;
    } else if (strcmp(a, "--html-out") == 0) {
      if (take_path(cfg->html_out, sizeof(cfg->html_out), a, i + 1 < argc ? argv[++i] : NULL, err, err_cap) != 0) return -1;
    } else if (strcmp(a, "--markdown-summary") == 0) {
      cfg->markdown_summary = true;
    } else if (strcmp(a, "--emit-todos") == 0) {
      if (take_path(cfg->emit_todos_path, sizeof(cfg->emit_todos_path), a, i + 1 < argc ? argv[++i] : NULL, err, err_cap) != 0) return -1;
    } else if (strcmp(a, "--from") == 0 && i + 1 < argc) {
      snprintf(cfg->explain_from, sizeof(cfg->explain_from), "%s", argv[++i]);
    } else if (strcmp(a, "--show-unreached") == 0) {
      cfg->show_unreached = true;
    } else if (strcmp(a, "--trial-stderr") == 0) {
      cfg->trial_stderr = true;
    } else if (strcmp(a, "--show-killed") == 0) {
      cfg->show_killed = true;
    } else if (strcmp(a, "--show-non-viable") == 0) {
      cfg->show_non_viable = true;
    } else if (strcmp(a, "--ignore-likely-equivalent") == 0) {
      note_noop_option(cfg, a);
      cfg->ignore_likely_equivalent = true;
    } else if (strcmp(a, "--min-score") == 0 && i + 1 < argc) {
      if (set_min_score(cfg, argv[++i], a, err, err_cap) != 0) return -1;
    } else if (strcmp(a, "--fail-on-gaps") == 0 || strcmp(a, "--no-fail-on-gaps") == 0) {
      cfg->fail_on_gaps = strcmp(a, "--fail-on-gaps") == 0; /* the last one counts */
      cli_has_gap_gate = true;
    } else if (strcmp(a, "--allow-signal-code") == 0) {
      cfg->allow_signal_code = true;
    } else if (strcmp(a, "--fail-on-empty") == 0) {
      cfg->fail_on_empty = true;
    } else if (strcmp(a, "--require-reached") == 0) {
      cfg->require_reached = true;
    } else if (strcmp(a, "-q") == 0 || strcmp(a, "--quiet") == 0) {
      cfg->quiet = true;
    } else if (strcmp(a, "-v") == 0 || strcmp(a, "--verbose") == 0) {
      cfg->verbose = true;
    } else if (strcmp(a, "--progress") == 0) {
      cfg->progress = true;
    } else if (a[0] == '-') {
      /* `--full=1`: a known option that takes no value; `--formatt=json` suggests from the name */
      char name[128];
      const char *eq = strncmp(a, "--", 2) == 0 ? strchr(a, '=') : NULL;
      snprintf(name, sizeof(name), "%.*s", eq ? (int)(eq - a) : (int)strlen(a), a);
      if (eq && is_known_flag_n(a, (size_t)(eq - a))) {
        snprintf(err, err_cap, "option '%s' does not take a value", name);
        return -1;
      }
      const char *sug = suggest_flag(name);
      if (sug) snprintf(err, err_cap, "unknown option '%s'. Did you mean '%s'?", a, sug);
      else snprintf(err, err_cap, "unknown option '%s'", a);
      return -1;
    } else {
      if (strcmp(cfg->subcommand, "explain") == 0 && !cfg->explain_target[0]) {
        snprintf(cfg->explain_target, sizeof(cfg->explain_target), "%s", a);
      } else {
        if (!a[0]) {
          snprintf(err, err_cap, "target path must not be empty");
          return -1;
        }
        if (!cli_has_include) {
          cfg->include_count = 0;
          cli_has_include = true;
        }
        if (cfg->include_count >= TMT_INCLUDE_MAX) {
          snprintf(err, err_cap, "too many target paths/includes (maximum %d)", TMT_INCLUDE_MAX);
          return -1;
        }
        snprintf(cfg->include_globs[cfg->include_count++], 256, "%s", a);
      }
    }
  }

  /* A target written as a line range (a.c:10-20, a.c:10) that names no file: --lines was meant.
     Taken as a path it matched the file's name up to the colon nowhere, or the whole file */
  for (int k = 0; k < cfg->include_count; k++) {
    char first[32], last[32];
    if (!tmt_target_looks_like_range(cfg->include_globs[k], first, last)) continue;
    char path[PATH_MAX + 600];
    const char *t = cfg->include_globs[k];
    if (t[0] == '/' || !cfg->project_dir[0]) snprintf(path, sizeof(path), "%s", t);
    else snprintf(path, sizeof(path), "%s/%s", cfg->project_dir, t);
    struct stat st;
    if (stat(path, &st) == 0) continue;
    size_t colon = strlen(t) - strlen(strrchr(t, ':'));
    snprintf(err, err_cap,
             "no file '%s': for lines %s%s%s of %.*s, use --lines %s (a target path names whole files)", t, first,
             last[0] ? "-" : "", last, (int)colon, t, t);
    return -1;
  }

  if (strcmp(cfg->subcommand, "baseline") == 0 && use_baseline_command(cfg, cli_has_gap_gate, err, err_cap) != 0) return -1;
  if (cfg->source_only && !cfg->profile_explicit) {
    cfg->profile = TMT_PROFILE_FULL;
  }
  if (cfg->profile == TMT_PROFILE_SOURCE_ONLY) {
    cfg->source_only = true;
  }
  if (cfg->has_test_killed_exit && cfg->has_test_error_exit) {
    snprintf(err, err_cap, "--test-killed-exit cannot be combined with --test-error-exit");
    return -1;
  }
  if (cfg->restore_outputs && cfg->keep_instrumented_outputs) {
    snprintf(err, err_cap, "--restore-outputs cannot be combined with --keep-instrumented-outputs");
    return -1;
  }
  if (cfg->undo_changes && !cfg->since_rev[0]) {
    snprintf(err, err_cap, "--undo-changes requires --since <REV>");
    return -1;
  }
  if (cfg->since_rev[0] && cfg->line_range_count > 0) {
    /* Their ranges used to be added together, so --lines brought back unchanged lines */
    snprintf(err, err_cap, "--lines cannot be combined with --since, which selects the changed lines itself");
    return -1;
  }
  return 0;
}
