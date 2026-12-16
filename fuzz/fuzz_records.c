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
    (void)tmt_candidate_matches(&cfg, "0123456789abcdef");
  }
  tmt_candidates_free(&cfg);
  char *text = fuzz_dup_cstr(data, size);
  (void)tmt_source_signal_call(text);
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
