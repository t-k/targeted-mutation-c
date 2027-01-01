#ifndef TMT_INTERNAL_H
#define TMT_INTERNAL_H

#include <fcntl.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stddef.h>
#include <sys/types.h>

#include "Custard.h"
#include "tmt_c_rt.h"
#include "tmt_verdict.h"

#define TMT_VERSION "0.29.0"

/* A struct stat's modification time as a struct timespec */
#ifdef __APPLE__
#define TMT_STAT_MTIME(st) ((st).st_mtimespec)
#else
#define TMT_STAT_MTIME(st) ((st).st_mtim)
#endif

/* Profile modes */
#define TMT_PROFILE_TARGETED     0
#define TMT_PROFILE_FULL         1
#define TMT_PROFILE_CONVENTIONAL 2
#define TMT_PROFILE_SOURCE_ONLY  3
#define TMT_PROFILE_LOGIC        4 /* targeted without the literal threshold rules */

/* Output formats */
#define TMT_FMT_AUTO     0
#define TMT_FMT_TEXT     1
#define TMT_FMT_JSON     2
#define TMT_FMT_JSONL    3
#define TMT_FMT_SARIF    4
#define TMT_FMT_MARKDOWN 5
#define TMT_FMT_HTML     6

typedef struct tmt_strbuf_s {
  char *data;
  size_t len;
  size_t cap;
} tmt_strbuf;

#define TMT_IGNORE_SPEC_LEN 256

#define TMT_SAN_NOT_RUN 0
#define TMT_SAN_SURVIVED 1     /* its tests passed in the sanitizer build too */
#define TMT_SAN_INCONCLUSIVE 2 /* the sanitizer build failed, timed out or could not run */
#define TMT_SAN_SKIPPED 3      /* not re-run there (sanitizer_skip says why) */
#define TMT_SAN_SKIP_EXCLUDED 1 /* its source is left out of the copy */
#define TMT_SAN_SKIP_MARGIN 2   /* a comparison-margin mutant with no overflow-free source form */
#define TMT_SAN_SKIP_MULTILINE 3 /* a comparison-margin mutant on an expression over several lines */
#define TMT_SAN_SKIP_LONG 4      /* its expression or replacement fills the record (may be cut there) */
#define TMT_SAN_SKIP_REWRITE 5   /* the source rewrite is refused (it would move a __LINE__, ...) */
#define TMT_SAN_SKIP_SCOPE 6     /* not an out-of-bounds suspect (--sanitizer-scope oob-suspect) */

#define TMT_SAN_SCOPE_OOB_SUSPECT 0 /* default: re-run only out-of-bounds suspects */
#define TMT_SAN_SCOPE_ALL         1 /* re-run every code survivor */

/* For arithmetic, bitwise and compound-assignment sites, flags above the operator kind in op: what
   C allows in place of the operator */
#define TMT_SRC_OP_MASK 0xffu
/* the operator in the low byte (a compound assignment by its operator: += is TMT_SRC_ADD) */
#define TMT_SRC_ADD 1u
#define TMT_SRC_SUB 2u
#define TMT_SRC_MUL 3u
#define TMT_SRC_DIV 4u
#define TMT_SRC_REM 5u
#define TMT_SRC_AND 6u
#define TMT_SRC_OR 7u
#define TMT_SRC_XOR 8u
#define TMT_SRC_SHL 9u
#define TMT_SRC_SHR 10u
#define TMT_SRC_LHS_PTR 0x100u
#define TMT_SRC_RHS_PTR 0x200u
#define TMT_SRC_FLOAT 0x400u
#define TMT_SRC_RHS_ZERO 0x800u  /* the right operand is the constant 0 */
#define TMT_SRC_RHS_UNIT 0x1000u /* ... the constant 1, or -1 of a signed type */
/* On a condition: tested for its own value (no comparison, &&, || or ! at its top) */
#define TMT_SRC_COND_PLAIN 0x2000u
/* On a condition, a guard, !, && and || (C++): an operator written on an operand may call a function of the program
   (a class, an enumeration, a template's type), so the rewrite asks for its truth with ?: alone */
#define TMT_SRC_OVERLOADS 0x4000u

/* The first site id of the sites judged by rebuilding the source (assign_site_ids in tmt_cc.c): far
   above any probe's, which count up from 0 */
#define TMT_SOURCE_SITE_BASE 0x80000000u

typedef struct tmt_site_s {
  uint32_t site_id;          /* runtime slot index within build */
  uint32_t rule;             /* primary rule (TMT_RULE_*) */
  uint32_t dom;              /* TMT_DOM_* */
  uint32_t op;               /* TMT_OP_* for comparisons */
  uint32_t start_off;        /* byte offset in source */
  uint32_t end_off;          /* byte offset in source */
  uint32_t op_start_off;     /* operator token byte offset */
  uint32_t op_end_off;
  uint32_t lhs_start_off;
  uint32_t lhs_end_off;
  uint32_t rhs_start_off;
  uint32_t rhs_end_off;
  uint32_t line;
  uint32_t col;
  uint32_t format_min, format_max; /* Estimated snprintf success range, zero maximum if unknown */
  uint32_t occurrence;       /* occurrence index within enclosing_fn */
  uint8_t probe_eligible;    /* 1 if safe for 1-build probe */
  uint8_t rhs_is_const;      /* 1 if RHS is constant integer */
  uint8_t is_unsigned;       /* 1 if unsigned domain */
  uint8_t ignored;           /* 1 if a tmt:ignore covers every mutant of the site */
  uint64_t rhs_const_u64;    /* constant RHS value in common type T */
  char source_sha256[65];    /* instrumented input, empty for legacy manifests */
  char file[512];            /* project-relative or canonical path */
  char enclosing_fn[128];
  char expr_text[256];
  char skip_reason[64];      /* reason if probe_eligible == 0 */
  char ignore_reason[128];   /* the reason when ignored is 1 */
  char ignore_spec[TMT_IGNORE_SPEC_LEN]; /* tmt:ignore directives on the site's lines (see util.c) */
  char alt_text[64];         /* replacement identifier for macro-swap */
  char stable_key[64];       /* move-resilient prefix hash */
} tmt_site;

/* Per-line count of candidates skipped because of macro expansion */
#define TMT_MACRO_LINE_MAX 64
typedef struct tmt_macro_line_s {
  char file[256];
  uint32_t line;
  uint32_t count;
} tmt_macro_line;

/* Captured libclang error diagnostics per scan (first N, formatted "file:line:col: error: ...") */
#define TMT_SCAN_DIAG_MAX 4
#define TMT_SCAN_DIAG_LEN 400

typedef struct tmt_site_list_s {
  tmt_site *items;
  size_t count;
  size_t cap;
  uint32_t skipped_macro;
  uint32_t skipped_const_ctx;
  uint32_t skipped_unsupported_type;
  uint32_t skipped_side_effect;
  uint32_t skipped_header;
  uint32_t skipped_out_of_range; /* mutable candidates outside --lines / --since ranges */
  uint32_t skipped_profile;      /* in-range operators only mutable with a wider profile (--full) */
  uint32_t name_run;             /* longest run of '_' in a name the compiler sees that holds "tmt_rt_" */
  uint32_t parse_errors;
  uint32_t parse_diag_count;
  bool fragment_absent; /* the translation unit parsed did not reach the file asked for */
  char parse_diags[TMT_SCAN_DIAG_MAX][TMT_SCAN_DIAG_LEN];
  tmt_macro_line *macro_lines;
  size_t macro_line_count;
  size_t macro_line_cap;
} tmt_site_list;

typedef struct tmt_mutant_s {
  char source_sha256[65];
  char id[32];               /* move-resilient 16-hex SHA-256 ID */
  uint64_t build_id;
  uint32_t site_id;
  uint32_t rule;
  uint32_t dom;
  uint32_t orig_op;
  uint32_t mut_op_or_mode;
  uint8_t is_unsigned;
  uint8_t probe_eligible;
  uint8_t uses_source_replay;
  uint8_t likely_equivalent;
  uint8_t suppressed;        /* suppressed by baseline or tmt:ignore */
  uint64_t param_u64;        /* threshold constant or 0 */
  uint32_t line;
  uint32_t col;
  uint32_t start_off;
  uint32_t end_off;
  char file[512];
  char enclosing_fn[128];
  char original[256];
  char replacement[256];
  char description[256];
  /* Evaluation result */
  uint32_t verdict;          /* TMT_V_* */
  char evidence[32];         /* observed / replayed / replayed-crash / source-replay / timeout-killed / prior-report / static */
  char timeout_evidence[16]; /* diverged / reached / "" */
  uint32_t format_min, format_max;
  char witness[128];         /* distinguishing input or interval */
  char interval_str[128];    /* undistinguished threshold interval */
  char killed_by[256];       /* test file or command that killed it */
  char detail[256];
  bool proof_without_reach;
  bool explicit_candidate;   /* selected by --candidate, possibly also by a report */
  char sanitizer_detail[256];
  double duration_sec;
  uint32_t build_copies;     /* number of compiled copies of this source mutant (0/1 = single) */
  uint8_t oob_suspect;       /* a surviving bound on an index or length: may read or write out of bounds */
  uint8_t limit_suspect;     /* a surviving guard against a limit near a type's maximum */
  uint8_t ignore_unmatched;  /* a tmt:ignore covers its expression, but none of its entries names this mutant */
  uint8_t sanitizer_result;  /* TMT_SAN_*: how a survivor fared in the sanitizer build */
  uint8_t sanitizer_skip;    /* TMT_SAN_SKIP_*: why it was not re-run there */
  uint8_t unswitched;        /* 1 + why it has no switch (an entry of tmt_unswitched_count), 0: nothing to tell */
} tmt_mutant;

typedef struct tmt_mutant_list_s {
  tmt_mutant *items;
  size_t count;
  size_t cap;
} tmt_mutant_list;

/* Limits of repeatable target options; more is an error, never dropped */
#define TMT_INCLUDE_MAX 256
#define TMT_EXCLUDE_MAX 64
#define TMT_LINE_RANGE_MAX 1024

typedef struct tmt_line_range_s {
  char path[512];
  uint32_t first;
  uint32_t last;
} tmt_line_range;

/* --parse-arg / parse_arg: extra arguments for the libclang parser only (never the real compiler) */
#define TMT_PARSE_ARG_MAX 256
#define TMT_PARSE_ARG_LEN 256

/* Build copies omit project-relative exclusions and bundle parent-relative inclusions. */
#define TMT_CLONE_EXCLUDE_MAX 16
#define TMT_CLONE_INCLUDE_MAX 16
#define TMT_OUTPUT_MAX 24 /* twelve outputs, each with a possible symlink name */
#define TMT_CLONE_EXCLUDE_LEN 256
#define TMT_CLONE_INCLUDE_LEN 256

/* Buffer capacity including trailing NUL (max command length: 8191 bytes) */
#define TMT_CMD_MAX 8192

/* A mutant ID or the start of one (--candidate, --candidates-from) */
typedef struct tmt_candidate_s {
  char prefix[17];
  bool direct;  /* --candidate, as opposed to --candidates-from */
  bool matched; /* checked before sharding */
} tmt_candidate;

typedef struct tmt_config_s {
  char subcommand[32];
  char project_dir[512];
  char work_dir[512];
  char config_path[512];
  char build_cmd[65536];
  const char *build_cmd_file;
  char test_cmd[TMT_CMD_MAX];
  char test_file_cmd[TMT_CMD_MAX];
  char proof_cmd[TMT_CMD_MAX];
  int proof_failure_exit;
  uint64_t test_killed_exit_mask[2]; /* bits 1..125: exit codes counted as killed */
  bool has_test_killed_exit;
  uint64_t test_error_exit_mask[2];  /* bits 1..125: exit codes counted as error */
  bool has_test_error_exit;
  /* Survivors are rebuilt and tested once more with these (a sanitizer build): a failure there
     kills them. The test command defaults to test_cmd. */
  char sanitizer_build_cmd[TMT_CMD_MAX];
  char sanitizer_test_cmd[TMT_CMD_MAX];
  char sanitizer_baseline_log[512];
  char test_files_glob[TMT_INCLUDE_MAX][512];
  int test_files_count;
  char since_rev[128];
  char baseline_path[512];
  char write_baseline_path[512];
  char checkpoint_path[512];
  char skip_killed_from[512];
  char out_path[512];
  char json_out[512];
  char jsonl_out[512];
  char sarif_out[512];
  char markdown_out[512];
  char html_out[512];
  char emit_todos_path[512];
  char explain_target[528];
  char explain_from[512];
  char after_abnormal_exit[512];
  char after_failed_trial[512];
  tmt_candidate *candidates; /* shared by the copies of a config; tmt_candidates_free */
  size_t candidate_count;
  size_t candidate_cap;
  bool candidates_selected;  /* a selection was made, also one of no mutant */
  const char *candidates_from;
  bool trial_stderr;
  char include_globs[TMT_INCLUDE_MAX][256];
  int include_count;
  char exclude_globs[TMT_EXCLUDE_MAX][256];
  int exclude_count;
  char exclude_rules[16][64];
  int exclude_rule_count;
  char only_rules[16][64];
  int only_rule_count;
  /* options accepted for parity with the other TMT tools that change nothing here, as given */
  char noop_options[256];
  tmt_line_range line_ranges[TMT_LINE_RANGE_MAX];
  int line_range_count;
  char parse_args[TMT_PARSE_ARG_MAX][TMT_PARSE_ARG_LEN]; /* extra libclang-only arguments */
  int parse_arg_count;
  char clone_excludes[TMT_CLONE_EXCLUDE_MAX][TMT_CLONE_EXCLUDE_LEN]; /* normalized, relative */
  char clone_includes[TMT_CLONE_INCLUDE_MAX][TMT_CLONE_INCLUDE_LEN]; /* normalized, relative */
  int clone_exclude_count;
  int clone_include_count;
  int profile;               /* TMT_PROFILE_* */
  bool clone_preflight;
  bool source_only;          /* rebuild/test source copies only (composable with --mutators) */
  bool profile_explicit;     /* profile was explicitly set by config or CLI */
  int format;                /* TMT_FMT_* */
  int jobs;
  int sanitizer_jobs;
  int sanitizer_scope;       /* TMT_SAN_SCOPE_* (default: TMT_SAN_SCOPE_OOB_SUSPECT) */
  bool sanitizer_replay;
  int shard_index;           /* 1-based, 0 = disabled */
  int shard_count;
  int audit_count;
  int sample_prior_killed;
  double timeout_sec;        /* <= 0 means adaptive 5s + 5*baseline */
  double baseline_timeout_sec;
  double sanitizer_baseline_timeout_sec;
  const char *baseline_timeout_source;
  const char *sanitizer_baseline_timeout_source;
  double build_timeout_sec;
  double kill_grace_sec;
  double min_score;          /* < 0 means disabled */
  bool no_config;
  bool include_headers;
  bool deterministic;
  bool verify_survivors;
  bool verify_unreached;
  bool timeout_as_killed;
  bool timeout_recheck_serial;
  bool undo_changes;
  bool no_weakened_tests;
  bool replace_baseline;
  bool checkpoint_reset_on_mismatch;
  bool report_only;
  bool network_none;
  bool shared_tmpdir; /* run commands with the inherited TMPDIR, not one of their own */
  bool restore_outputs; /* put back the programs the instrumented build replaced */
  bool keep_instrumented_outputs; /* leave the build outputs tmt-cc wrote in the project */
  bool allow_concurrent_runs;     /* take no lock on the project (take_tree_lock in campaign.c) */
  char source_cc[1100]; /* same CC name for the source-only baseline and its incremental replays */
  const char *resolved_outputs[TMT_OUTPUT_MAX]; /* borrowed from run_analyze for the walk and copies */
  size_t resolved_output_count;
  char outputs_log[1100]; /* set by tmt_run_analyze: where tmt-cc records its outputs (TMT_OUTPUTS_LOG) */
  bool markdown_summary;
  bool show_unreached;
  bool show_killed;
  bool show_non_viable;
  bool ignore_likely_equivalent;
  bool fail_on_gaps;       /* a complete run with unsuppressed gaps exits 2 (the default) */
  bool allow_signal_code;  /* also run the mutants of code that sends signals */
  bool fail_on_empty;
  bool fail_on_parse_error;
  bool require_reached;
  bool audit_ignores;
  bool quiet;
  bool verbose;
  bool progress;
} tmt_config;

/* Why a scan produced (or failed to produce) mutation sites; shown for zero-site and parse-error runs */
typedef struct tmt_scan_summary_s {
  tmt_strbuf selection_diags;
  uint32_t files_scanned;
  uint32_t unscanned_count;
  char unscanned_files[16][512];
  uint32_t parse_error_files;
  uint32_t parse_errors;
  uint32_t out_of_range;
  uint32_t skipped_profile;
  uint32_t skipped_macro;
  uint32_t skipped_const_ctx;
  uint32_t skipped_unsupported_type;
  uint32_t filtered_by_rule;      /* mutants dropped by --only-rules / --exclude-rules */
  uint32_t filtered_by_selection; /* mutants dropped by --candidate / --shard */
  uint32_t diag_count;
  char diags[TMT_SCAN_DIAG_MAX][TMT_SCAN_DIAG_LEN];
  bool args_from_error_file;
  char args_file[512];            /* file whose parser arguments are shown */
  char parser_args[1024];         /* compiler arguments handed to libclang for args_file */
  uint32_t macro_line_count;
  uint32_t macro_line_overflow;
  tmt_macro_line macro_lines[TMT_MACRO_LINE_MAX];
} tmt_scan_summary;

typedef struct tmt_stats_s {
  uint32_t total_sites;
  uint32_t total_mutants;
  uint32_t killed;
  uint32_t survived;
  uint32_t reached_evidence;
  uint32_t reported_gaps;
  uint32_t suppressed_gaps;
  uint32_t unreached;
  uint32_t non_viable;
  uint32_t ignored;
  uint32_t incomplete;
  bool incomplete_selection;
  uint32_t timed_out;
  uint32_t grace_exited;
  uint32_t forced_kills;
  uint32_t unevaluated;
  uint32_t probe_replays;
  uint32_t source_replays;
  uint32_t avoided_replays;
  uint32_t proof_replays, proof_kills, proof_inconclusive, proof_skipped;
  double proof_sec;
  uint32_t sanitizer_candidates;   /* survivors before sanitizer filtering */
  uint32_t sanitizer_oob_suspects; /* of those, the ones flagged as out-of-bounds suspects */
  uint32_t sanitizer_replays; /* survivors rebuilt with sanitizer_build_cmd */
  uint32_t sanitizer_kills;   /* of those, the ones the sanitizer build killed */
  uint32_t sanitizer_prior_kills;  /* sanitizer kills restored from a checkpoint before this run */
  uint32_t sanitizer_inconclusive; /* of those, the ones it could not judge */
  uint32_t sanitizer_skipped;      /* survivors not re-run there (each with its reason) */
  uint32_t skipped_prior_killed;
  bool interrupted;
  uint32_t interrupted_code;
  bool link_args_limit;
  bool baseline_failed;
  char sanitizer_baseline_log[512];
  bool diagnostic_complete;
  char baseline_error[1536];
  char incomplete_reason[1536]; /* why a run left mutants undecided without stopping (e.g. tmt-cc failed) */
  double baseline_build_sec;
  double baseline_sec;
  double total_sec;
  /* where the time went: everything before the first mutant (scan, copies, the baseline build and
     tests, the copy check, the sanitizer baseline), the mutants, the sanitizer re-runs */
  double setup_sec;
  double mutants_sec;
  double sanitizer_sec;
  uint32_t merged_build_copies;   /* duplicate compiled copies folded into another finding */
  tmt_scan_summary scan;
} tmt_stats;

/* cc_flags.c: how tmt-cc hands a flag of the wrapped compiler command on */
#define TMT_CCF_PARSE   1 /* to libclang and to the instrumented compile */
#define TMT_CCF_COMPILE 2 /* to the instrumented compile only */
#define TMT_CCF_DROP    3 /* to neither (output, dependency, linker and warning flags) */
/* Class of flag (an argument starting with '-'); *value_args is 1 when the next argument is its value */
int tmt_cc_flag_class(const char *flag, int *value_args);
/* The narrower set libclang received before 0.4: retried when the full set makes libclang fail */
bool tmt_cc_flag_conservative(const char *flag);

/* util.c */
void sb_init(tmt_strbuf *sb);
void sb_free(tmt_strbuf *sb);
int sb_append(tmt_strbuf *sb, const char *s, size_t n);
int sb_append_str(tmt_strbuf *sb, const char *s);
int sb_appendf(tmt_strbuf *sb, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
void sb_append_json_escaped(tmt_strbuf *sb, const char *s);
size_t tmt_utf8_seq_len(const unsigned char *p);
char *tmt_read_file(const char *path, size_t *out_len);
int tmt_write_file_atomic(const char *path, const void *data, size_t len);
int tmt_mkdir_p(const char *path);
/* A copy of a regular file with its mode and times, at a path (relative to dirfd, as for openat)
   that must not exist yet */
int tmt_copy_file(int srcfd, const char *src, int dirfd, const char *dst);
/* The same from a file that is open; and into one, its content, mode and times, from the beginning */
int tmt_copy_open_file(int in, int dirfd, const char *dst);
int tmt_copy_into(int in, int out);
bool tmt_file_is_object(const char *path);
bool tmt_file_is_archive(const char *path);
void tmt_sha256(const uint8_t *data, size_t len, uint8_t out[32]);
void tmt_sha256_hex(const uint8_t *data, size_t len, char out[65]);
int tmt_sha256_fd_hex(int fd, char out[65], bool (*cancel)(uint32_t *)); /* reads to EOF, caller closes */
int tmt_sha256_file_hex(const char *path, char out[65], bool (*cancel)(uint32_t *));
uint64_t tmt_fnv1a64(const void *data, size_t len);
void tmt_sanitize_terminal(const char *in, char *out, size_t out_cap);
/* --parse-arg with its relative path (if any) made absolute against the project root */
#define TMT_PARSE_ARG_RESOLVED_LEN (4096 + TMT_PARSE_ARG_LEN)
void tmt_resolve_parse_arg(const char *abs_proj, const char *prev_arg, const char *arg,
                           char *out, size_t out_cap);
int tmt_edit_distance(const char *a, const char *b);
/* Clone exclusions: a normalized project-relative path ("a/b", no ".", "..", empty or leading "/") */
int tmt_clone_exclude_normalize(const char *in, char *out, size_t out_cap, char *err, size_t err_cap);
int tmt_clone_include_normalize(const char *in, char *out, size_t out_cap, int *out_up_depth, char *err, size_t err_cap);
#define TMT_CLONE_KEEP    0 /* clone the entry as a whole */
#define TMT_CLONE_DESCEND 1 /* an exclusion lies below this directory: copy it entry by entry */
#define TMT_CLONE_SKIP    2 /* the entry is excluded or lies inside an exclusion */
/* fold_case: compare ASCII letters without case (a case-insensitive volume) */
int tmt_clone_exclude_relation(const char *rel, const char (*excludes)[TMT_CLONE_EXCLUDE_LEN], int count,
                               bool fold_case);
/* tmt:ignore directives. A directive (the text after "tmt:ignore") is either a bare reason, which
   ignores every mutant, or "[entry,...] reason". An entry is "rule", "rule@col", "rule:replacement"
   or "rule@col:replacement"; "*" stands for every rule, col is the 1-based column shown in the
   report, and replacement is the mutant's replacement text (blanks do not matter). Rule names match
   whole. A site keeps the directives that apply to it as a spec: items "<entries>\x1e<reason>"
   joined by "\x1f" (a bare directive has the entries "*"). */
bool tmt_ignore_spec_append(char *spec, size_t cap, const char *after_tag);
/* Append an item covering every mutant with this reason, taken as it is (scan records before 0.4.0) */
bool tmt_ignore_spec_append_all(char *spec, size_t cap, const char *reason);
bool tmt_ignore_spec_match(const char *spec, uint32_t rule, uint32_t col, const char *replacement,
                           char reason_out[128]);
/* Every mutant at col is covered, whatever its rule or replacement */
bool tmt_ignore_spec_covers_all(const char *spec, uint32_t col, char reason_out[128]);

/* The tmt:ignore directives of a source file. Only comments hold directives (not string or
   character literals), and only the first tag of a comment counts. A directive covers the sites
   on every line its comment spans and, when the comment ends on a line holding nothing else
   (code-free), the sites starting on the next line. */
typedef struct tmt_ignore_directive_s {
  uint32_t first_line, last_line; /* 1-based lines of the comment */
  char *item;                     /* spec item */
} tmt_ignore_directive;
typedef struct tmt_ignore_map_s {
  size_t nlines;
  size_t *line_start;             /* offset of each line */
  uint8_t *code;                  /* per line: holds something besides comments and blanks */
  size_t ndir;
  tmt_ignore_directive *dirs;
} tmt_ignore_map;
int tmt_ignore_map_build(const char *src, size_t len, tmt_ignore_map *map);
void tmt_ignore_map_free(tmt_ignore_map *map);
/* Append the directives covering a site src[start_off, end_off) to spec (cap bytes) */
void tmt_ignore_map_apply(const tmt_ignore_map *map, size_t start_off, size_t end_off, char *spec, size_t cap);
bool tmt_glob_match(const char *pattern, const char *text);
bool tmt_path_matches_pattern(const char *abs_proj, const char *raw_pat, const char *rel_path);
const char *tmt_rule_name(uint32_t rule);
bool tmt_target_looks_like_range(const char *t, char first[32], char last[32]);
uint32_t tmt_rule_from_name(const char *name);
const char *tmt_verdict_name(uint32_t verdict);
const char *tmt_op_symbol(uint32_t op);
const char *tmt_dom_name(uint32_t dom);
void tmt_format_literal(uint32_t dom, uint64_t val_u64, char *out, size_t out_cap);
void tmt_site_list_free(tmt_site_list *list);
int tmt_site_list_push(tmt_site_list *list, const tmt_site *s);
void tmt_mutant_list_free(tmt_mutant_list *list);
int tmt_mutant_list_push(tmt_mutant_list *list, const tmt_mutant *m);
double tmt_now_sec(void);
void tmt_compute_mutant_id(const char *file, const char *fn, const char *expr,
                           uint32_t occ, const char *rule, const char *repl,
                           char out_id[32]);

/* ast_clang.c */
typedef struct tmt_scan_opts_s {
  const char *project_root;
  const char *translation_unit;
  int profile;
  bool source_only;
  bool signed_wraps; /* the command compiles with -fwrapv */
  bool include_headers;
  const tmt_line_range *line_ranges;
  int line_range_count;
  void (*visit_include)(const char *path, void *data);
  void *include_data;
} tmt_scan_opts;

int tmt_ast_scan_file(const char *abs_path, const char *rel_path,
                      const char *const *cc_args, int cc_argc,
                      const tmt_scan_opts *opts, tmt_site_list *out);

/* header_context.c */
typedef struct tmt_header_context_s {
  char *record;
  size_t record_len;
  const char *source;
  const char *directory;
  const char *input_path;
  const char **args;
  int argc;
  bool scanned;
  bool incomplete;
  bool reused; /* recorded by an earlier build whose output is still in place */
  size_t alternatives; /* reused: other recorded compiles that would do, with different arguments */
  tmt_strbuf includes;
} tmt_header_context;

/* Compiles a --source-only baseline remembers in the project for later incremental builds
   (TMT_COMPILE_RECORDS=<key>:<project>). Each is good only while the output it wrote is the same
   file, unwritten since. */
void tmt_compile_record_save(const char *source, const char *directory, const char *input_path,
                             const char *const *args, int argc, const char *output);
/* For checkpoint scans, failed points to an initially empty PATH_MAX buffer for the first bad record. */
tmt_header_context *tmt_compile_records_merge(const char *abs_proj, const char *key, tmt_header_context *contexts,
                                              size_t *count, char *failed);

void tmt_header_context_record(const char *workdir, uint64_t build_id, const char *source,
                               const char *directory, const char *input_path, const char *const *args, int argc);
tmt_header_context *tmt_header_contexts_load(const char *workdir, uint64_t build_id, size_t *count, char *failed);
const tmt_header_context *tmt_header_context_find(tmt_header_context *contexts, size_t count,
                                                  const char *header);
const tmt_header_context *tmt_source_context_find(tmt_header_context *contexts, size_t count, const char *source);
void tmt_header_contexts_free(tmt_header_context *contexts, size_t count);

/* scan_diag.c */
void tmt_scan_summary_add(tmt_scan_summary *sum, const char *rel_path, const tmt_site_list *sites,
                          const char *const *cc_args, int cc_argc);
int tmt_scan_record_write(const char *workdir, uint64_t build_id, const char *abs_path, const char *rel_path,
                          const tmt_site_list *sites, const char *const *cc_args, int cc_argc);
void tmt_scan_records_load_paths(const char *workdir, uint64_t build_id, tmt_scan_summary *sum, tmt_strbuf *paths);
void tmt_scan_records_load(const char *workdir, uint64_t build_id, tmt_scan_summary *sum);
void tmt_scan_summary_warn(const tmt_scan_summary *sum, FILE *fp);
bool tmt_scan_summary_notable(const tmt_scan_summary *sum, uint32_t total_mutants);
void tmt_scan_summary_text(const tmt_scan_summary *sum, uint32_t total_mutants, tmt_strbuf *out);
void tmt_scan_summary_json(const tmt_scan_summary *sum, tmt_strbuf *out);

/* instrument.c */
void tmt_instrument_set_source_name(const char *path);
int tmt_instrument_source(const char *src, size_t src_len,
                          const tmt_site_list *sites, uint32_t base_site_id,
                          uint64_t build_id, char **out_src, size_t *out_len);
/* The source of a comparison-margin mutant that computes what its probe does without overflow: the
   original result where the margin would leave the type (a GNU statement expression, under
   __extension__). -1 when the mutant is not one, its expression holds a comment or was cut, or the
   form does not fit in cap. */
int tmt_margin_source_form(const tmt_mutant *m, char *out, size_t cap);
/* Whether the source can be rewritten from the mutant's record: a text that fills its record may
   have been cut off there */
bool tmt_mutant_texts_whole(const tmt_mutant *m);
int tmt_apply_single_source_mutant(const char *src, size_t src_len,
                                   const tmt_mutant *m, char **out_src, size_t *out_len);
uint32_t tmt_site_arith_swap(uint32_t op);
void tmt_expand_site_mutants(const tmt_site *s, uint64_t build_id, int profile,
                             bool source_only, bool source_margins, tmt_mutant_list *out);

/* tmt_cc.c */
bool tmt_cc_flag_rejected(const tmt_site_list *sites, const char *flag);
int tmt_cc_main(int argc, char **argv, bool is_cxx, bool record_only);

#define TMT_TEST_EXIT_PASS   0
#define TMT_TEST_EXIT_KILLED 1
#define TMT_TEST_EXIT_ERROR  2
int tmt_classify_test_exit(const tmt_config *cfg, int exit_code, int term_sig, const char *resource_error);
void tmt_format_slow_baseline_note(const tmt_config *cfg, double baseline_sec, double mutant_timeout,
                                   char *out, size_t cap);

/* config.c */
void tmt_config_init_defaults(tmt_config *cfg);
int tmt_config_load_file(tmt_config *cfg, const char *path, char *err, size_t err_cap);
int tmt_config_autodiscover(tmt_config *cfg, char *err, size_t err_cap);

/* candidates.c */
int tmt_candidate_add(tmt_config *cfg, const char *prefix, char *err, size_t err_cap);
/* Select the IDs a file lists, or the mutants a JSON or JSONL report leaves open */
int tmt_candidates_load(tmt_config *cfg, const char *path, char *err, size_t err_cap);
void tmt_candidates_free(tmt_config *cfg);
bool tmt_candidate_matches(const tmt_config *cfg, tmt_mutant *m, bool filtered);
void tmt_candidates_warn_unmatched(const tmt_config *cfg);
/* The first function that sends a signal the C text calls or takes the address of, or NULL. What is unclear
   counts. "": the text could not be checked (no memory), which counts too */
const char *tmt_source_signal_call(const char *src);
/* The same for a text read from a file; "" also for NULL and for a text with a NUL byte */
const char *tmt_text_signal_call(const char *text, size_t len);
/* Mark the mutants of every file that sends signals as ignored, so that none of them runs, and say so
   on stderr (with --allow-signal-code, only warn). since_rev: what a pr-revert mutant reverts to.
   compiled: what tmt-cc found in the sources as it compiled them (NULL: it compiled none).
   Returns TMT_SIGNAL_* (tmt_gate_policy.h); for TMT_SIGNAL_REFUSE_RUN, err says why. */
typedef struct tmt_compile_checks_s {
  const char *text; /* of TMT_SIGNAL_SOURCES, NUL-terminated; NULL: it is not there, or cannot be read */
  size_t len;
  uint64_t build_id;
} tmt_compile_checks;
uint32_t tmt_refuse_signal_targets(const tmt_config *cfg, const char *abs_proj, const tmt_compile_checks *compiled,
                                   tmt_mutant_list *mutants, char *err, size_t err_cap);
/* What the text of the file called when tmt-cc compiled it, in any object of the build, or NULL. "" when the
   records do not tell: they are damaged, or none speaks of the object that holds the site */
const char *tmt_compiled_signal_call(const tmt_compile_checks *compiled, const char *file, uint32_t site_id);
/* Whether the mutant was ignored by tmt_refuse_signal_targets, not by a tmt:ignore */
bool tmt_mutant_held_for_signals(const tmt_mutant *m);
/* In the work directory: a line for each source tmt-cc compiled with probes and each of its ranges of site IDs,
   "build id, first ID, number of IDs, call, file", so that a check that left no record is not taken for one that
   found nothing. The call: "-" for none, "?" for a text that could not be checked */
#define TMT_SIGNAL_SOURCES "signal-sources.log"
#define TMT_SIGNAL_RECORD_FMT "%016" PRIx64 "\t%08" PRIx32 "\t%08" PRIx32 "\t%s\t%s\n"
int tmt_cli_parse(int argc, char **argv, tmt_config *cfg, char *err, size_t err_cap);
/* Refuses (-1) a command line in which two options name one file to write, however the path is spelled */
int tmt_config_check_outputs(const tmt_config *cfg, char *err, size_t err_cap);
int tmt_output_is_target(const tmt_config *cfg, const char *path);

/* runner.c */
typedef struct {
  const char *name;
  size_t done, total;
  double start, last, interval;
  struct tmt_output_capture *capture;
  bool failure_log;
  int *fixture_stdout;
} tmt_setup_progress;

typedef struct {
  uint64_t hashes[32];
  char sources[32][256];
  size_t count;
} tmt_compile_list;

tmt_setup_progress tmt_setup_start(const tmt_config *cfg, const char *name, size_t total);
typedef struct tmt_proc_result_s {
  int exit_code;
  int term_sig;
  bool timed_out;
  bool grace_exited;
  bool forced_kill;
  bool spawn_failed;
  int failure_errno;
  const char *failure_step;
  bool saw_rt_err;
  /* stderr said a process was stopped by a signal (make's "*** [t] Killed", a driver's "failed due to
     signal"), read over the whole stream: a parallel build's later output cannot push it out */
  bool saw_signal_msg;
  const char *resource_error;
  double elapsed_sec;
  char stderr_tail[1024];
  char failure_log[896];
} tmt_proc_result;

#define TMT_LOG_LIMIT (16u * 1024u * 1024u)
typedef struct {
  FILE *file;
  size_t written;
  char tail[400];
  size_t tail_len;
  bool truncated;
} tmt_log_stream;

typedef struct tmt_output_capture {
  tmt_log_stream out, err;
  bool full;
  bool failed;
  const char *phase, *command;
  tmt_proc_result result;
} tmt_output_capture;


void tmt_process_failure(char detail[256], const char *where, const tmt_proc_result *r);
void tmt_append_trial_stderr(char detail[256], const tmt_proc_result *r);
void tmt_append_labeled_stderr(char detail[256], const tmt_proc_result *r, const char *label);
void tmt_runner_install_signal_handlers(void);
/* Each command gets a TMPDIR of its own under the inherited one, removed once it ends (the default),
   or the inherited TMPDIR itself */
void tmt_runner_set_private_tmpdir(bool on);
/* A directory to work in by name. Reading it is not needed, only searching: its mode may be 0300 */
#ifndef O_PATH
#ifdef __O_PATH
#define O_PATH __O_PATH
#endif
#endif
#if defined(O_SEARCH)
#define OPEN_DIR_FLAGS (O_SEARCH | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC)
#elif defined(O_PATH)
#define OPEN_DIR_FLAGS (O_PATH | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC)
#else
#define OPEN_DIR_FLAGS (O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC)
#endif
/* proc_stop.c */
typedef struct {
  pid_t pid;
  uint64_t start; /* with the pid, names one process for good */
  size_t by;      /* what put it in another group than the command's: its place in the tree, from 1 */
  bool there;     /* it ran at the last look */
  bool told;      /* it got SIGTERM */
  bool left_to_other; /* that one stops it, or one above */
  bool in_group;  /* the command's own */
} tmt_proc_id;
typedef struct {
  tmt_proc_id *items;
  size_t count, cap;
  bool blind;     /* no process table just now, or not all of the command's in it: the rest is known by the group only */
  uint64_t not_before; /* when the command started, 0 if unknown: what is older has to be confirmed as its descendant */
  uint64_t group_told; /* when the group got SIGTERM as one, in the unit of start */
  bool missed;    /* one ended while the table was read, or could not be read just then */
  double blind_since;
  bool begun;     /* the stop has begun */
  double begun_at; /* the first SIGTERM, or the beginning until there is one */
  bool signalled;
} tmt_proc_tree;  /* what a command that is to be stopped had started */
typedef enum {
  TMT_STOP_GOING,
  TMT_STOP_LEFT,  /* the command had ended by itself: nothing was done */
  TMT_STOP_DONE,
  TMT_STOP_FORCED /* some of it ran on until SIGKILL */
} tmt_stop;
uint64_t tmt_proc_start(pid_t pid); /* 0: not known */
tmt_stop tmt_stop_step(tmt_proc_tree *tree, pid_t command, double grace, bool ended_too);
void tmt_proc_tree_free(tmt_proc_tree *tree);

void tmt_runner_spawn_lock(void);
void tmt_runner_spawn_unlock(void);
bool tmt_runner_shared_tmpdir_in_project(const char *abs_proj);
/* With TMPDIR inside the project, give the commands' own TMPDIRs a home that build copies leave out
   (<project>/.tmt-c-work/tmp); 0 when placed or not needed, -1 when it cannot be made */
int tmt_runner_place_private_tmpdirs(const char *abs_proj);
void tmt_runner_unplace_private_tmpdirs(void);
/* The directory private TMPDIRs are made in: the inherited TMPDIR, or /tmp, made absolute ("" when
   it does not resolve: commands then keep the inherited TMPDIR) */
const char *tmt_runner_tmp_base(void);
/* Whether commands get a TMPDIR of their own */
bool tmt_runner_private_tmpdir(void);
/* How many commands left a TMPDIR that could not be removed whole, and the first of them */
unsigned tmt_runner_tmp_leftovers(char *first, size_t cap);
/* The entries the user owns in the temporary directories (the inherited TMPDIR and /tmp), taken
   before a run; after it, the entries that appeared and are still there are named on fp */
typedef struct tmt_tmp_snapshot_s {
  char dir[1024];
  char **names; /* sorted */
  size_t count;
  bool taken;
} tmt_tmp_snapshot;
void tmt_tmp_snapshot_take(tmt_tmp_snapshot snaps[2]);
size_t tmt_tmp_snapshot_report(tmt_tmp_snapshot snaps[2], FILE *fp);
bool tmt_runner_interrupted(uint32_t *out_code);
bool tmt_runner_rm_rf_safe(const char *dir);
int tmt_runner_exec(const tmt_mutant *mutant, const char *cmd, const char *cwd, const char *const *extra_env,
                    double timeout_sec, double kill_grace_sec, bool network_none,
                    tmt_proc_result *out);
int tmt_runner_exec_setup(tmt_setup_progress *phase, const char *cmd, const char *cwd,
                          const char *const *extra_env, double timeout_sec, double kill_grace_sec,
                          bool network_none, tmt_proc_result *out);
int tmt_runner_exec_build(tmt_setup_progress *phase, tmt_compile_list *list, const char *target,
                          const char *cmd, const char *cwd, const char *const *extra_env, double timeout_sec,
                          double kill_grace_sec, bool network_none, tmt_proc_result *out);

/* baseline.c */
/* The whole of a regular file through fd (NUL-terminated), or NULL */
char *read_fd_all(int fd, size_t *out_len);
int tmt_baseline_validate_write_target(const char *path, bool replace, char *err, size_t err_cap);
int tmt_baseline_apply(const char *path, tmt_mutant_list *mutants, char *err, size_t err_cap);
int tmt_baseline_write(const char *path, const tmt_mutant_list *mutants,
                       bool replace, const tmt_stats *stats, char *err, size_t err_cap);
int tmt_checkpoint_load(const char *path, const char *expected_fp,
                        tmt_mutant_list *mutants, bool reset_on_mismatch);
int tmt_checkpoint_append(const char *path, const char *fp, const tmt_mutant *m);

/* source_replay.c */
int tmt_prior_kills(const char *path, char **snapshot, tmt_mutant_list *mutants, char *err, size_t cap);
void tmt_selection_note(tmt_scan_summary *scan, const char *root, const char *name, const char *why);
int tmt_git_apply_since(tmt_config *cfg, const char *abs_proj,
                        tmt_mutant_list *undo_mutants, tmt_scan_summary *scan, char *err, size_t err_cap);
/* A project file as it was at a revision (git show), or NULL */
char *tmt_git_file_at(const char *abs_proj, const char *rev, const char *rel_file, size_t *out_len);
/* Whether Git tells that the revision holds no such file. False also when Git fails: that tells nothing */
bool tmt_git_file_absent(const char *abs_proj, const char *rev, const char *rel_file);
/* Call once the project's build outputs exist (after the baseline), before any source replay */
void tmt_source_replay_outputs_built(void);
/* With entries, also collect NUL-separated records for the checkpoint, using the copy exclusions. */
int tmt_source_replay_validate_includes(const tmt_config *cfg, const char *abs_proj, const char *workdir,
                                        tmt_strbuf *entries, char *err, size_t err_cap);
/* Build and test the unmutated project in a build copy (clone_exclude applied). Source mutants are
   judged in such copies, so a copy that fails on its own would count every one as killed. touch_files
   (project-relative) get a new modification time in the copy so an incremental build recompiles
   them, as it will for a mutant. sanitizer only selects the error message. */
typedef struct {
  bool timed_out;
  char detail[236];
} tmt_copy_failure;

int tmt_source_replay_check_copy(const tmt_config *cfg, const char *abs_proj, const char *workdir,
                                 double timeout_sec, const char *timeout_flag, tmt_copy_failure *failure,
                                 const char *const *touch_files, size_t touch_count,
                                 bool sanitizer, double *test_sec, char *log_written, size_t log_written_cap,
                                 char *err, size_t err_cap);
/* An expression comparing something named like an index or a length (i, idx, len, n_items, buf->size,
   sizeof ...): a survivor there may read or write out of bounds without any test noticing */
bool tmt_expr_mentions_bound(const char *expr);
/* An expression comparing with a limit near a type's maximum (SIZE_MAX, UINT32_MAX, a name holding
   MAX, an integer literal of 2^31 or more): a survivor there takes a huge input to tell apart */
bool tmt_expr_mentions_limit(const char *expr);
/* The work directory's own exclusion (project-relative) when it lies inside the project */
bool tmt_source_replay_workdir_exclusion(const tmt_config *cfg, const char *abs_proj, const char *workdir,
                                         char *out, size_t cap);
/* rel_file lies in a path left out of the build copies (such a mutant is reported as an error) */
bool tmt_source_replay_excluded(const tmt_config *cfg, const char *abs_proj, const char *workdir,
                                const char *rel_file);
typedef enum { TMT_PROOF_PASS, TMT_PROOF_FAIL, TMT_PROOF_UNKNOWN } tmt_proof_result;
tmt_proof_result tmt_proof_trial(const tmt_config *cfg, const char *abs_proj, const char *workdir,
                                 const tmt_mutant *m, bool control, char detail[256]);
int tmt_source_replay_mutant(const tmt_config *cfg, const char *abs_proj, const char *workdir,
                             size_t trial_idx, double timeout_sec, const tmt_mutant *m,
                             uint32_t *out_verdict, char out_evidence[32], char out_detail[256], double *test_sec, double *build_sec,
                             tmt_compile_list *list);

/* campaign.c */
bool resolve_output(const char *path, char *out);
bool path_matches_output_cfg(const tmt_config *cfg, const char *abs_file);
int tmt_run_analyze(const tmt_config *cfg, tmt_mutant_list *mutants, tmt_stats *stats);
int tmt_run_list(const tmt_config *cfg, tmt_mutant_list *mutants, tmt_stats *stats);

/* report.c */
int tmt_report_emit(const tmt_config *cfg, const tmt_mutant_list *mutants,
                    const tmt_stats *stats, FILE *stream, int fmt);
void tmt_append_mutant_json(tmt_strbuf *sb, const tmt_mutant *m);
int tmt_report_write_all(const tmt_config *cfg, const tmt_mutant_list *mutants,
                         const tmt_stats *stats);
int tmt_report_emit_todos(const char *path, const tmt_mutant_list *mutants,
                          char *err, size_t err_cap);
int tmt_run_explain(const tmt_config *cfg);

#endif
