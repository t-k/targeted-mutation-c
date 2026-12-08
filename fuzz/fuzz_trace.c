/* Trace .done files and link manifests: written by instrumented test processes and by tmt-cc,
   read back by the campaign. Includes campaign.c to reach its static parsers. */
#include "../src/c/campaign.c"
#include "fuzz_common.h"

/* Build ID of the seed corpus trace (fuzz/corpus/trace/baseline.done), so its header validates */
#define SEED_BUILD_ID 0xb109f2419eabebfcULL

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
  const char *dir = fuzz_scratch_dir();
  char done_path[640], mdir[640], mpath[700];
  snprintf(done_path, sizeof(done_path), "%s/mod-1.done", dir);
  snprintf(mdir, sizeof(mdir), "%s/manifests", dir);
  snprintf(mpath, sizeof(mpath), "%s/m.tsv", mdir);
  mkdir(mdir, 0700);
  fuzz_write_file(done_path, data, size);
  fuzz_write_file(mpath, data, size);

  trace_summary full;
  if (trace_summary_init_full(&full) == 0) {
    (void)parse_and_merge_done(done_path, SEED_BUILD_ID, &full);
    trace_summary_free(&full);
  }
  trace_summary single;
  trace_summary_init_target(&single, size > 0 ? data[0] : 0u);
  (void)parse_and_merge_done(done_path, SEED_BUILD_ID, &single);
  trace_summary_free(&single);

  tmt_site_list sites = {0};
  uint64_t bid = 0;
  bool mismatch = false;
  int manifests = 0;
  (void)load_manifests(dir, 0x1ULL, &bid, &sites, &mismatch, &manifests);
  (void)load_manifests(dir, 0ULL, &bid, &sites, &mismatch, &manifests);
  tmt_site_list_free(&sites);
  return 0;
}
