#ifndef TMT_FUZZ_COMMON_H
#define TMT_FUZZ_COMMON_H

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

/* Per-process scratch directory for harnesses whose targets read files by path */
static const char *fuzz_scratch_dir(void) {
  static char dir[512];
  if (!dir[0]) {
    const char *base = getenv("TMPDIR");
    if (!base || !base[0]) base = "/tmp";
    snprintf(dir, sizeof(dir), "%s/tmt-fuzz-XXXXXX", base);
    if (!mkdtemp(dir)) abort();
  }
  return dir;
}

static void fuzz_write_file(const char *path, const uint8_t *data, size_t size) {
  FILE *fp = fopen(path, "wb");
  if (!fp) abort();
  if (size > 0 && fwrite(data, 1, size, fp) != size) abort();
  fclose(fp);
}

/* NUL-terminated copy of the input (callers free it) */
static char *fuzz_dup_cstr(const uint8_t *data, size_t size) {
  char *s = (char *)malloc(size + 1);
  if (!s) abort();
  if (size > 0) memcpy(s, data, size);
  s[size] = '\0';
  return s;
}

#endif
