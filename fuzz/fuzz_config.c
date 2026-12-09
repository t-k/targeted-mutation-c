/* tmt.toml loader: a project file that may come from an untrusted repository */
#define _POSIX_C_SOURCE 200809L
#define _XOPEN_SOURCE 700
#ifdef __APPLE__
#define _DARWIN_C_SOURCE
#endif

#include "tmt_internal.h"
#include "fuzz_common.h"

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
  char path[640];
  snprintf(path, sizeof(path), "%s/tmt.toml", fuzz_scratch_dir());
  fuzz_write_file(path, data, size);

  static tmt_config cfg; /* large struct: keep it off the stack */
  tmt_config_init_defaults(&cfg);
  char err[512] = {0};
  int rc = tmt_config_load_file(&cfg, path, err, sizeof(err));
  if (rc == 0) {
    /* Bounded counts are what the rest of the tool indexes with */
    if (cfg.include_count < 0 || cfg.include_count > TMT_INCLUDE_MAX) abort();
    if (cfg.exclude_count < 0 || cfg.exclude_count > TMT_EXCLUDE_MAX) abort();
    if (cfg.parse_arg_count < 0 || cfg.parse_arg_count > TMT_PARSE_ARG_MAX) abort();
    if (cfg.line_range_count < 0 || cfg.line_range_count > TMT_LINE_RANGE_MAX) abort();
    if (strlen(cfg.build_cmd) >= TMT_CMD_MAX || strlen(cfg.test_cmd) >= TMT_CMD_MAX) abort();
  }
  return 0;
}
