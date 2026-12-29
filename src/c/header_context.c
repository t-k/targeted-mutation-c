#define _POSIX_C_SOURCE 200809L
#define _XOPEN_SOURCE 700
#ifdef __APPLE__
#define _DARWIN_C_SOURCE
#endif

#include "tmt_internal.h"

#include <dirent.h>
#include <errno.h>
#include <inttypes.h>
#include <limits.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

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

static char *read_record(const char *path, size_t *len) {
  struct stat st;
  if (lstat(path, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size > HEADER_RECORD_MAX) return NULL;
  return tmt_read_file(path, len);
}

/* Takes ownership of record, also when it is refused */
static bool parse_context(char *record, size_t len, tmt_header_context *ctx) {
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

/* This build's own compiles first, then those an earlier build recorded */
static int compare_context(const void *a, const void *b) {
  const tmt_header_context *x = a, *y = b;
  if (x->reused != y->reused) return x->reused ? 1 : -1;
  size_t common = x->record_len < y->record_len ? x->record_len : y->record_len;
  int order = memcmp(x->record, y->record, common);
  if (order != 0) return order;
  return (x->record_len > y->record_len) - (x->record_len < y->record_len);
}

tmt_header_context *tmt_header_contexts_load(const char *workdir, uint64_t build_id, size_t *count, char *failed) {
  char dir[1024], prefix[18];
  header_record_prefix(workdir, build_id, dir, prefix);
  *count = 0;
  if (strlen(workdir) + sizeof("/header-contexts") > sizeof(dir)) {
    if (failed) snprintf(failed, PATH_MAX, "%s", dir);
    return NULL;
  }
  DIR *d = opendir(dir);
  if (!d) {
    /* A build without compiler invocations creates no context directory. */
    struct stat st;
    if (failed && (errno != ENOENT || !lstat(dir, &st) || errno != ENOENT)) snprintf(failed, PATH_MAX, "%s", dir);
    return NULL;
  }
  tmt_header_context *contexts = NULL;
  size_t cap = 0;
  for (;;) {
    errno = 0;
    struct dirent *entry = readdir(d);
    if (!entry) {
      if (errno && failed) snprintf(failed, PATH_MAX, "%s", dir);
      break;
    }
    if (strncmp(entry->d_name, prefix, 17) != 0) continue;
    if (strlen(entry->d_name) != 81) {
      if (failed) { snprintf(failed, PATH_MAX, "%s/%s", dir, entry->d_name); break; }
      continue;
    }
    if (*count == cap) {
      size_t next = cap ? cap * 2 : 32;
      tmt_header_context *grown = realloc(contexts, next * sizeof(*grown));
      if (!grown) { if (failed) snprintf(failed, PATH_MAX, "%s", dir); break; }
      contexts = grown;
      cap = next;
    }
    char path[1120];
    snprintf(path, sizeof(path), "%s/%.81s", dir, entry->d_name);
    size_t len = 0;
    char *record = read_record(path, &len);
    if (record && failed) {
      char hash[65];
      tmt_sha256_hex((const uint8_t *)record, len, hash);
      if (strcmp(entry->d_name + 17, hash)) { snprintf(failed, PATH_MAX, "%s", path); free(record); break; }
    }
    if (parse_context(record, len, &contexts[*count])) (*count)++;
    else if (failed) { snprintf(failed, PATH_MAX, "%s", path); break; }
  }
  if (closedir(d) && failed && !failed[0]) snprintf(failed, PATH_MAX, "%s", dir);
  if (*count > 1) qsort(contexts, *count, sizeof(*contexts), compare_context);
  return contexts;
}

#define COMPILE_RECORDS ".tmt-c-work/compiles"

/* <project>/.tmt-c-work/compiles as real directories, never through a link; false when there is
   none (create makes it, ignored by Git) */
static bool compile_records_dir(const char *abs_proj, bool create, char dir[PATH_MAX]) {
  static const char *const names[] = { ".tmt-c-work", COMPILE_RECORDS };
  for (int i = 0; i < 2; i++) {
    struct stat st;
    int n = snprintf(dir, PATH_MAX, "%s/%s", abs_proj, names[i]);
    if (n < 0 || n >= PATH_MAX) { errno = ENAMETOOLONG; return false; }
    if (create) (void)mkdir(dir, 0700);
    if (lstat(dir, &st) != 0) return false;
    if (!S_ISDIR(st.st_mode)) { errno = ENOTDIR; return false; }
    if (create && i == 0) {
      char ignore[PATH_MAX];
      n = snprintf(ignore, sizeof(ignore), "%s/.gitignore", dir);
      if (n > 0 && (size_t)n < sizeof(ignore) && lstat(ignore, &st) != 0) tmt_write_file_atomic(ignore, "*\n", 2);
    }
  }
  return true;
}

/* The file now at path, to tell whether anything wrote it since the compile */
static bool output_identity(const char *path, char out[160]) {
  struct stat st;
  if (lstat(path, &st) != 0 || !S_ISREG(st.st_mode)) return false;
  snprintf(out, 160, "%llu %llu %lld %lld %ld", (unsigned long long)st.st_dev, (unsigned long long)st.st_ino,
           (long long)st.st_size, (long long)TMT_STAT_MTIME(st).tv_sec, (long)TMT_STAT_MTIME(st).tv_nsec);
  return true;
}

void tmt_compile_record_save(const char *source, const char *directory, const char *input_path,
                             const char *const *args, int argc, const char *output) {
  const char *env = getenv("TMT_COMPILE_RECORDS"); /* <64 hex digits>:<project> */
  char abs_out[PATH_MAX], identity[160], dir[PATH_MAX], key[65];
  if (!env || strlen(env) < 67 || env[64] != ':' || env[65] != '/') return;
  const char *proj = env + 65;
  size_t plen = strlen(proj);
  if (!realpath(output, abs_out)) return;
  /* A replay of a nested run inherits this environment: its sources and outputs lie in another tree. An
     output beside the project (make O=../out) of a source in it is one of its own */
  bool own_output = strncmp(abs_out, proj, plen) == 0 && abs_out[plen] == '/';
  if (!own_output && (strncmp(source, proj, plen) != 0 || source[plen] != '/')) return;
  if (!output_identity(abs_out, identity) || !compile_records_dir(proj, true, dir)) return;
  snprintf(key, sizeof(key), "%.64s", env);
  tmt_strbuf record;
  sb_init(&record);
  bool ok = sb_append(&record, abs_out, strlen(abs_out) + 1) == 0 &&
            sb_append(&record, input_path, strlen(input_path) + 1) == 0;
  char name[65], path[PATH_MAX + 80];
  if (ok) tmt_sha256_hex((const uint8_t *)record.data, record.len, name);
  sb_free(&record);
  sb_init(&record);
  const char *fields[] = { key, abs_out, identity, source, directory, input_path };
  for (size_t i = 0; i < sizeof(fields) / sizeof(fields[0]) && ok; i++) {
    ok = sb_append(&record, fields[i], strlen(fields[i]) + 1) == 0;
  }
  for (int i = 0; i < argc && ok; i++) ok = sb_append(&record, args[i], strlen(args[i]) + 1) == 0;
  if (ok && record.len <= HEADER_RECORD_MAX) {
    snprintf(path, sizeof(path), "%s/%s", dir, name);
    tmt_write_file_atomic(path, record.data, record.len);
  }
  sb_free(&record);
}

/* The compile a stored record describes, if key is the one it was made with and its output is still
   the file that compile wrote. A record that fails is left where it is: another run may be replacing it */
static char *live_compile(const char *path, const char *key, size_t *len, bool *complete) {
  char *record = read_record(path, len);
  if (!record) { if (complete) *complete = false; return NULL; }
  const char *fields[3];
  size_t off = 0;
  for (int i = 0; i < 3; i++) {
    const char *end = off < *len ? memchr(record + off, '\0', *len - off) : NULL;
    if (!end) {
      if (complete) *complete = false;
      free(record);
      return NULL;
    }
    fields[i] = record + off;
    off = (size_t)(end - record) + 1;
  }
  char now[160];
  if (strcmp(fields[0], key) != 0 || !output_identity(fields[1], now) || strcmp(now, fields[2]) != 0) {
    free(record);
    return NULL;
  }
  *len -= off;
  memmove(record, record + off, *len);
  return record;
}

static bool names_its_source(const tmt_header_context *ctx) {
  char resolved[PATH_MAX];
  return realpath(ctx->input_path, resolved) && strcmp(resolved, ctx->source) == 0;
}

tmt_header_context *tmt_compile_records_merge(const char *abs_proj, const char *key, tmt_header_context *contexts,
                                              size_t *count, char *failed) {
  char dir[PATH_MAX];
  if (!compile_records_dir(abs_proj, false, dir)) {
    if (failed && errno != ENOENT) snprintf(failed, PATH_MAX, "%s", dir);
    return contexts;
  }
  DIR *d = opendir(dir);
  if (!d) {
    if (failed) snprintf(failed, PATH_MAX, "%s", dir);
    return contexts;
  }
  for (;;) {
    errno = 0;
    struct dirent *entry = readdir(d);
    if (!entry) {
      if (errno && failed) snprintf(failed, PATH_MAX, "%s", dir);
      break;
    }
    if (strlen(entry->d_name) != 64 || strspn(entry->d_name, "0123456789abcdef") != 64) continue;
    char path[PATH_MAX + 80];
    snprintf(path, sizeof(path), "%s/%.64s", dir, entry->d_name);
    size_t len = 0;
    bool valid = true;
    char *record = live_compile(path, key, &len, &valid);
    if (!valid && failed) { snprintf(failed, PATH_MAX, "%s", path); break; }
    bool known = false; /* this build's own records are stored as well, and one compile per output */
    for (size_t i = 0; record && i < *count && !known; i++) {
      known = contexts[i].record_len == len && memcmp(contexts[i].record, record, len) == 0;
    }
    if (!record || known) {
      free(record);
      continue;
    }
    tmt_header_context *grown = realloc(contexts, (*count + 1) * sizeof(*grown));
    if (!grown) {
      if (failed) snprintf(failed, PATH_MAX, "%s", path);
      free(record);
      break;
    }
    contexts = grown;
    if (!parse_context(record, len, &contexts[*count])) {
      if (failed) { snprintf(failed, PATH_MAX, "%s", path); break; }
      continue;
    }
    if (!names_its_source(&contexts[*count])) { /* a link that names another source by now */
      free(contexts[*count].args);
      free(contexts[*count].record);
      continue;
    }
    contexts[(*count)++].reused = true;
  }
  if (closedir(d) && failed && !failed[0]) snprintf(failed, PATH_MAX, "%s", dir);
  if (*count > 1) qsort(contexts, *count, sizeof(*contexts), compare_context);
  return contexts;
}

static bool same_args(const tmt_header_context *a, const tmt_header_context *b) {
  if (a->argc != b->argc) return false;
  for (int i = 0; i < a->argc; i++) {
    if (strcmp(a->args[i], b->args[i]) != 0) return false;
  }
  return true;
}

const tmt_header_context *tmt_source_context_find(tmt_header_context *contexts, size_t count, const char *source) {
  /* Sorted records give the same choice regardless of parallel compile order. */
  tmt_header_context *found = NULL;
  for (size_t i = 0; i < count; i++) {
    if (strcmp(contexts[i].source, source) != 0 || !names_its_source(&contexts[i])) continue;
    if (!found) {
      found = &contexts[i];
      if (!found->reused) break;
      found->alternatives = 0;
    } else {
      found->alternatives += !same_args(found, &contexts[i]);
    }
  }
  return found;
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

static bool context_includes(tmt_header_context *ctx, const char *header) {
  if (!ctx->scanned && !names_its_source(ctx)) {
    /* The input is gone, or names another source by now: what this compile included is unknown */
    ctx->incomplete = ctx->scanned = true;
  }
  if (!ctx->scanned) {
    tmt_scan_opts opts = { .visit_include = collect_include, .include_data = ctx };
    tmt_site_list scan;
    if (tmt_ast_scan_file(ctx->input_path, ctx->source, ctx->args, ctx->argc, &opts, &scan) != 0 ||
        scan.parse_errors) ctx->incomplete = true;
    ctx->scanned = true;
  }
  for (size_t off = 0; off < ctx->includes.len;) {
    const char *included = ctx->includes.data + off;
    if (strcmp(included, header) == 0) return true;
    off += strlen(included) + 1;
  }
  return false;
}

const tmt_header_context *tmt_header_context_find(tmt_header_context *contexts, size_t count,
                                                  const char *header) {
  for (size_t i = 0; i < count; i++) {
    tmt_header_context *ctx = &contexts[i];
    if (!context_includes(ctx, header)) continue;
    ctx->alternatives = 0;
    for (size_t j = i + 1; ctx->reused && j < count; j++) {
      ctx->alternatives += !same_args(ctx, &contexts[j]) && context_includes(&contexts[j], header);
    }
    return ctx;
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
