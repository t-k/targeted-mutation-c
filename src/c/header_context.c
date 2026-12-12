#define _POSIX_C_SOURCE 200809L
#define _XOPEN_SOURCE 700

#include "tmt_internal.h"

#include <dirent.h>
#include <inttypes.h>
#include <limits.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#define HEADER_RECORD_MAX (4 * 1024 * 1024)

static void header_record_prefix(const char *workdir, uint64_t build_id,
                                 char dir[1024], char prefix[18]) {
  snprintf(dir, 1024, "%s/header-contexts", workdir);
  snprintf(prefix, 18, "%016" PRIx64 "-", build_id);
}

void tmt_header_context_record(const char *workdir, uint64_t build_id, const char *source,
                               const char *directory, const char *input_path, const char *const *args, int argc) {
  tmt_strbuf record;
  sb_init(&record);
  /* NUL-delimited fields preserve empty arguments and whitespace in file names and defines. */
  bool ok = sb_append(&record, source, strlen(source) + 1) == 0 &&
            sb_append(&record, directory, strlen(directory) + 1) == 0 &&
            sb_append(&record, input_path, strlen(input_path) + 1) == 0;
  for (int i = 0; i < argc && ok; i++) {
    ok = sb_append(&record, args[i], strlen(args[i]) + 1) == 0;
  }
  if (ok && record.len <= HEADER_RECORD_MAX) {
    char dir[1024], prefix[18], hash[65], path[1120];
    header_record_prefix(workdir, build_id, dir, prefix);
    tmt_sha256_hex((const uint8_t *)record.data, record.len, hash);
    snprintf(path, sizeof(path), "%s/%s%s", dir, prefix, hash);
    if (tmt_mkdir_p(dir) == 0) tmt_write_file_atomic(path, record.data, record.len);
  }
  sb_free(&record);
}

static bool read_context(const char *path, tmt_header_context *ctx) {
  struct stat st;
  if (lstat(path, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size > HEADER_RECORD_MAX) return false;
  size_t len = 0;
  char *record = tmt_read_file(path, &len);
  if (!record) return false;
  if (len < 4 || len > HEADER_RECORD_MAX || record[len - 1] != '\0' || record[0] != '/') {
    free(record);
    return false;
  }
  const char *end = record + len;
  const char *dir = record + strlen(record) + 1;
  if (dir == end || *dir != '/') {
    free(record);
    return false;
  }
  /* Keep the input spelling: a symlink can change where its quoted includes are resolved. */
  const char *input_path = dir + strlen(dir) + 1;
  if (input_path == end || *input_path != '/') {
    free(record);
    return false;
  }
  const char *first_arg = input_path + strlen(input_path) + 1;
  int argc = 2;
  for (const char *p = first_arg; p < end; p += strlen(p) + 1) argc++;
  const char **args = calloc((size_t)argc, sizeof(*args));
  if (!args) {
    free(record);
    return false;
  }
  args[0] = "-working-directory";
  args[1] = dir;
  int i = 2;
  for (const char *p = first_arg; p < end; p += strlen(p) + 1) args[i++] = p;
  *ctx = (tmt_header_context){
    .record = record, .record_len = len, .source = record, .directory = dir, .input_path = input_path, .args = args, .argc = argc,
  };
  return true;
}

static int compare_context(const void *a, const void *b) {
  const tmt_header_context *x = a, *y = b;
  size_t common = x->record_len < y->record_len ? x->record_len : y->record_len;
  int order = memcmp(x->record, y->record, common);
  if (order != 0) return order;
  return (x->record_len > y->record_len) - (x->record_len < y->record_len);
}

tmt_header_context *tmt_header_contexts_load(const char *workdir, uint64_t build_id, size_t *count) {
  char dir[1024], prefix[18];
  header_record_prefix(workdir, build_id, dir, prefix);
  *count = 0;
  DIR *d = opendir(dir);
  if (!d) return NULL;
  tmt_header_context *contexts = NULL;
  size_t cap = 0;
  struct dirent *entry;
  while ((entry = readdir(d)) != NULL) {
    if (strlen(entry->d_name) != 81 || strncmp(entry->d_name, prefix, 17) != 0) continue;
    if (*count == cap) {
      size_t next = cap ? cap * 2 : 32;
      tmt_header_context *grown = realloc(contexts, next * sizeof(*grown));
      if (!grown) break;
      contexts = grown;
      cap = next;
    }
    char path[1120];
    snprintf(path, sizeof(path), "%s/%.81s", dir, entry->d_name);
    if (read_context(path, &contexts[*count])) (*count)++;
  }
  closedir(d);
  if (*count > 1) qsort(contexts, *count, sizeof(*contexts), compare_context);
  return contexts;
}

static void collect_include(const char *path, void *data) {
  tmt_header_context *ctx = data;
  char relative[PATH_MAX], resolved[PATH_MAX];
  if (path[0] != '/') {
    int n = snprintf(relative, sizeof(relative), "%s/%s", ctx->directory, path);
    if (n < 0 || (size_t)n >= sizeof(relative)) {
      ctx->incomplete = true;
      return;
    }
    path = relative;
  }
  if (!realpath(path, resolved) || sb_append(&ctx->includes, resolved, strlen(resolved) + 1) != 0)
    ctx->incomplete = true;
}

const tmt_header_context *tmt_header_context_find(tmt_header_context *contexts, size_t count,
                                                  const char *header) {
  for (size_t i = 0; i < count; i++) {
    tmt_header_context *ctx = &contexts[i];
    if (!ctx->scanned) {
      tmt_scan_opts opts = { .visit_include = collect_include, .include_data = ctx };
      tmt_site_list scan;
      if (tmt_ast_scan_file(ctx->input_path, ctx->source, ctx->args, ctx->argc, &opts, &scan) != 0 ||
          scan.parse_errors) ctx->incomplete = true;
      ctx->scanned = true;
    }
    for (size_t off = 0; off < ctx->includes.len;) {
      const char *included = ctx->includes.data + off;
      if (strcmp(included, header) == 0) return ctx;
      off += strlen(included) + 1;
    }
  }
  return NULL;
}

void tmt_header_contexts_free(tmt_header_context *contexts, size_t count) {
  for (size_t i = 0; i < count; i++) {
    free(contexts[i].args);
    free(contexts[i].record);
    sb_free(&contexts[i].includes);
  }
  free(contexts);
}
