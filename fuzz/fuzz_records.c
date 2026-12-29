/* Files tmtc reads back from disk: checkpoint, baseline, tmt-cc scan records and --candidates-from */
#define _POSIX_C_SOURCE 200809L
#define _XOPEN_SOURCE 700
#ifdef __APPLE__
#define _DARWIN_C_SOURCE
#endif

#include "tmt_internal.h"
#include "fuzz_common.h"

static void seed_mutants(tmt_mutant_list *list) {
  static const char *ids[] = { "0123456789abcdef", "0123456789abcdef", "fedcba9876543210" };
  for (size_t i = 0; i < sizeof(ids) / sizeof(ids[0]); i++) {
    tmt_mutant m;
    memset(&m, 0, sizeof(m));
    snprintf(m.id, sizeof(m.id), "%s", ids[i]);
    snprintf(m.file, sizeof(m.file), "a.c");
    snprintf(m.enclosing_fn, sizeof(m.enclosing_fn), "f");
    snprintf(m.original, sizeof(m.original), "a < b");
    snprintf(m.replacement, sizeof(m.replacement), "a <= b");
    m.rule = 1;
    m.verdict = TMT_V_INPUT_GAP;
    tmt_mutant_list_push(list, &m);
  }
}

static bool same_call(const char *a, const char *b) {
  return a && b ? strcmp(a, b) == 0 : a == b;
}

/* The signal call found in a source does not depend on where its lines are continued, nor on a directive
   that ends before it */
static void check_signal_call(const char *text, size_t at) {
  static const char directive[] = "#endif\n";
  const char *call = tmt_source_signal_call(text);
  const size_t len = strlen(text), head = sizeof(directive) - 1;
  char *other = malloc(head + len + 3);
  if (!other) abort();
  memcpy(other, directive, head);
  memcpy(other + head, text, len + 1);
  if (!same_call(call, tmt_source_signal_call(other))) abort();

  at %= len + 1;
  size_t before = at; /* past a backslash and blanks, or within \r\n, the new line would end another line */
  while (before > 0 && strchr(" \t\v\f", text[before - 1])) before--;
  if ((before == 0 || text[before - 1] != '\\') && !(at > 0 && text[at - 1] == '\r' && text[at] == '\n')) {
    memcpy(other, text, at);
    memcpy(other + at, "\\\n", 2);
    memcpy(other + at + 2, text + at, len - at + 1);
    if (!same_call(call, tmt_source_signal_call(other))) abort();
  }
  free(other);
}

/* Whatever stands in the record of the compiles: it says "no signal" of a site only by a line of its own that
   covers it, and never when the text after a whole line is damaged */
static void check_compile_record(const uint8_t *data, size_t size) {
  static const char line[] = "00000000000000ab\t00000000\t00000001\t-\ta.c\n";
  const size_t head = sizeof(line) - 1;
  char *text = malloc(head + size + 1);
  if (!text) abort();
  memcpy(text, line, head);
  if (size) memcpy(text + head, data, size);
  text[head + size] = '\0';
  const tmt_compile_checks with = { text, head + size, 0xab }, alone = { text + head, size, 0xab };
  const bool damaged = size && (memchr(data, 0, size) || data[size - 1] != '\n');
  if (damaged && (!tmt_compiled_signal_call(&with, "a.c", 0) || !tmt_compiled_signal_call(&alone, "a.c", 0))) abort();
  if (!tmt_compiled_signal_call(&alone, "a.c", 0) && !strstr(text + head, "\t-\ta.c\n")) abort();
  free(text);
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
  const char *dir = fuzz_scratch_dir();
  char path[640], scan_dir[640], scan_path[700];
  snprintf(path, sizeof(path), "%s/input.tsv", dir);
  snprintf(scan_dir, sizeof(scan_dir), "%s/scan", dir);
  snprintf(scan_path, sizeof(scan_path), "%s/record.tsv", scan_dir);
  mkdir(scan_dir, 0700);
  fuzz_write_file(path, data, size);
  fuzz_write_file(scan_path, data, size);

  tmt_mutant_list mutants = {0};
  seed_mutants(&mutants);
  (void)tmt_checkpoint_load(path, "fp", &mutants, false);
  char err[256];
  (void)tmt_baseline_apply(path, &mutants, err, sizeof(err));
  tmt_mutant_list_free(&mutants);

  /* --candidates-from: a list or a report selects hex IDs only */
  static tmt_config cfg; /* large struct: keep it off the stack */
  tmt_config_init_defaults(&cfg);
  cfg.quiet = true;
  char cerr[512];
  if (tmt_candidates_load(&cfg, path, cerr, sizeof(cerr)) == 0) {
    if (!cfg.candidates_selected) abort();
    for (size_t i = 0; i < cfg.candidate_count; i++) {
      const char *id = cfg.candidates[i].prefix;
      if (!id[0] || strspn(id, "0123456789abcdef") != strlen(id)) abort();
    }
    tmt_mutant sample = {.id = "0123456789abcdef"};
    (void)tmt_candidate_matches(&cfg, &sample, false);
  }
  tmt_candidates_free(&cfg);
  check_compile_record(data, size);
  char *text = fuzz_dup_cstr(data, size);
  check_signal_call(text, size > 1 ? (size_t)data[0] * 256 + data[size - 1] : 0);
  free(text);

  tmt_scan_summary sum;
  memset(&sum, 0, sizeof(sum));
  tmt_scan_records_load(dir, 0x1ULL, &sum);
  if (sum.diag_count > TMT_SCAN_DIAG_MAX) abort();
  tmt_strbuf sb;
  sb_init(&sb);
  tmt_scan_summary_text(&sum, 0, &sb);
  tmt_scan_summary_json(&sum, &sb);
  sb_free(&sb);
  return 0;
}
