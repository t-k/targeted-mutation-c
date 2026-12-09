/* Link manifests written by tmt-cc: the SITE2 records of 0.4.0 carry the rules a tmt:ignore
   covers, and SITE records from an older tmt-cc (a persistent --work-dir) still load.
   Includes campaign.c to reach its static reader. */
#include "../src/c/campaign.c"

#include <assert.h>

#define FIELDS "1\t1\t3\t1\t10\t15\t12\t13\t10\t11\t14\t15\t2\t10\t1\t1\t1\t0\t0000000000000005\tf.c\tf\ta < 5"

static void write_manifest(const char *dir, const char *body) {
  char mdir[640], path[700];
  snprintf(mdir, sizeof(mdir), "%s/manifests", dir);
  mkdir(mdir, 0700);
  snprintf(path, sizeof(path), "%s/m.tsv", mdir);
  FILE *f = fopen(path, "w");
  assert(f);
  fprintf(f, "MANIFEST\t00000000000000ab\n%s", body);
  fclose(f);
}

static void expect_site(const char *dir, const char *site_line, uint8_t ignored, uint32_t mask,
                        const char *reason) {
  char body[1024];
  snprintf(body, sizeof(body), "%s\n", site_line);
  write_manifest(dir, body);
  tmt_site_list sites = {0};
  uint64_t bid = 0;
  bool mismatch = false;
  int count = 0;
  assert(load_manifests(dir, 0xabULL, &bid, &sites, &mismatch, &count) == 0);
  if (sites.count != 1 || sites.items[0].ignored != ignored || sites.items[0].ignore_rule_mask != mask ||
      strcmp(sites.items[0].ignore_reason, reason) != 0) {
    fprintf(stderr, "'%s': count %zu ignored %u/%u mask %x/%x reason '%s'/'%s'\n", site_line, sites.count,
            sites.count ? sites.items[0].ignored : 0, ignored, sites.count ? sites.items[0].ignore_rule_mask : 0,
            mask, sites.count ? sites.items[0].ignore_reason : "", reason);
    assert(0);
  }
  assert(sites.items[0].line == 2 && sites.items[0].col == 10 && strcmp(sites.items[0].expr_text, "a < 5") == 0);
  tmt_site_list_free(&sites);
}

int main(int argc, char **argv) {
  assert(argc == 2);
  const char *dir = argv[1];
  /* SITE2: mask, then reason (scanf drops the blanks before it) */
  expect_site(dir, "SITE2\t" FIELDS "\t0\t-", 0, 0, "");
  expect_site(dir, "SITE2\t" FIELDS "\tffffffff\t equivalent", 1, 0, "equivalent");
  expect_site(dir, "SITE2\t" FIELDS "\tffffffff\t-", 1, 0, "");
  expect_site(dir, "SITE2\t" FIELDS "\t2\t boundary only", 0, 2, "boundary only");
  /* SITE (before 0.4.0): any reason ignores the whole site; a reason that reads as hex is still a reason */
  expect_site(dir, "SITE\t" FIELDS "\t-", 0, 0, "");
  expect_site(dir, "SITE\t" FIELDS "\t equivalent", 1, 0, "equivalent");
  expect_site(dir, "SITE\t" FIELDS "\tabc", 1, 0, "abc");
  expect_site(dir, "SITE\t" FIELDS, 0, 0, "");
  printf("test_manifest: ALL PASSED\n");
  return 0;
}
