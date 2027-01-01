#define _POSIX_C_SOURCE 200809L

#include "tmt_internal.h"

#include <dirent.h>
#include <inttypes.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

/* Records are a few hundred bytes; anything larger in the work directory is not one */
#define SCAN_RECORD_MAX_BYTES (64 * 1024)

/* Scan diagnostics: why a scan found (or failed to find) mutation sites.
 * tmt-cc persists one record per in-scope translation unit; the campaign
 * aggregates the records (or direct-scan results) into tmt_scan_summary. */

/* Drop a UTF-8 sequence that the buffer limit cut in the middle, so reports stay valid UTF-8 */
static void trim_partial_utf8(char *text) {
  size_t len = strlen(text);
  size_t lead = len;
  while (lead > 0 && ((unsigned char)text[lead - 1] & 0xc0) == 0x80) lead--;
  if (lead == 0) return;
  unsigned char first = (unsigned char)text[lead - 1];
  size_t expected = first >= 0xf0 ? 4 : first >= 0xe0 ? 3 : first >= 0xc0 ? 2 : 1;
  if (expected > 1 && len - (lead - 1) < expected) text[lead - 1] = '\0';
}

static void copy_one_line(char *dst, size_t cap, const char *src) {
  tmt_sanitize_terminal(src ? src : "", dst, cap);
  trim_partial_utf8(dst);
}

static void join_args(const char *const *cc_args, int cc_argc, char *out, size_t cap) {
  size_t used = 0;
  out[0] = '\0';
  for (int i = 0; i < cc_argc; i++) {
    char clean[512];
    copy_one_line(clean, sizeof(clean), cc_args[i]);
    size_t need = strlen(clean) + (i > 0 ? 1 : 0);
    if (used + need + 5 >= cap) {
      snprintf(out + used, cap - used, " ...");
      return;
    }
    used += (size_t)snprintf(out + used, cap - used, "%s%s", i > 0 ? " " : "", clean);
  }
}

static void summary_add_counts(tmt_scan_summary *sum, const char *rel_path, const char *args,
                               uint32_t parse_errors, uint32_t out_of_range, uint32_t skipped_profile,
                               uint32_t skipped_macro, uint32_t skipped_const_ctx,
                               uint32_t skipped_unsupported_type) {
  sum->files_scanned++;
  sum->out_of_range += out_of_range;
  sum->skipped_profile += skipped_profile;
  sum->skipped_macro += skipped_macro;
  sum->skipped_const_ctx += skipped_const_ctx;
  sum->skipped_unsupported_type += skipped_unsupported_type;
  bool is_error_file = parse_errors > 0;
  if (is_error_file) {
    sum->parse_error_files++;
    sum->parse_errors += parse_errors;
  }
  /* Show the arguments of the first file that failed to parse, else of the first scanned file */
  if (!sum->args_file[0] || (is_error_file && !sum->args_from_error_file)) {
    copy_one_line(sum->args_file, sizeof(sum->args_file), rel_path);
    copy_one_line(sum->parser_args, sizeof(sum->parser_args), args);
    sum->args_from_error_file = is_error_file;
  }
}

/* A diagnostic that is no parse error: the OpenMP regions ast_clang.c could not look into. Sets the
   number of regions and files, and where the first one is */
static bool parse_openmp_note(const char *diag, unsigned *regions, unsigned *files, const char **first) {
  int at = 0;
  if (sscanf(diag, "OpenMP: %u region(s) not scanned in %u file(s) (first: %n", regions, files, &at) != 2 || at == 0) {
    return false;
  }
  *first = diag + at;
  return true;
}

/* The place of the summary's OpenMP note (one for all files), or diag_count */
static uint32_t openmp_note_index(const tmt_scan_summary *sum) {
  unsigned regions, files;
  const char *first;
  uint32_t i = 0;
  while (i < sum->diag_count && !parse_openmp_note(sum->diags[i], &regions, &files, &first)) i++;
  return i;
}

static unsigned openmp_regions(const tmt_scan_summary *sum) {
  unsigned regions = 0, files = 0;
  const char *first;
  uint32_t i = openmp_note_index(sum);
  return i < sum->diag_count && parse_openmp_note(sum->diags[i], &regions, &files, &first) ? regions : 0;
}

/* How many of the diagnostics kept are parse errors */
static uint32_t error_diag_count(const tmt_scan_summary *sum) {
  return sum->diag_count - (openmp_note_index(sum) < sum->diag_count ? 1 : 0);
}

static void warn_openmp(const char *note, FILE *fp) {
  fprintf(fp, "[tmtc] warning: %s\n"
              "[tmtc]   libclang does not show the code in these regions, so none of it is mutated. "
              "To mutate it, run again with --source-only --parse-arg -fno-openmp\n", note);
}

static void summary_add_diag(tmt_scan_summary *sum, const char *diag) {
  unsigned regions, files;
  const char *first;
  if (parse_openmp_note(diag, &regions, &files, &first)) {
    uint32_t at = openmp_note_index(sum);
    unsigned had_regions, had_files;
    const char *had_first;
    if (at < sum->diag_count && parse_openmp_note(sum->diags[at], &had_regions, &had_files, &had_first)) {
      char merged[TMT_SCAN_DIAG_LEN];
      snprintf(merged, sizeof(merged), "OpenMP: %u region(s) not scanned in %u file(s) (first: %s",
               had_regions + regions, had_files + files, had_first);
      copy_one_line(sum->diags[at], TMT_SCAN_DIAG_LEN, merged);
      return;
    }
    if (sum->diag_count == TMT_SCAN_DIAG_MAX) sum->diag_count--; /* it replaces an error, which "... more" then counts */
  }
  if (sum->diag_count >= TMT_SCAN_DIAG_MAX || !diag[0]) return;
  copy_one_line(sum->diags[sum->diag_count], TMT_SCAN_DIAG_LEN, diag);
  sum->diag_count++;
}

static void summary_add_macro_line(tmt_scan_summary *sum, const char *file, uint32_t line, uint32_t count) {
  if (!count || !file || !file[0]) return;
  for (uint32_t i = 0; i < sum->macro_line_count; i++) {
    if (sum->macro_lines[i].line == line && strcmp(sum->macro_lines[i].file, file) == 0) {
      sum->macro_lines[i].count += count;
      return;
    }
  }
  if (sum->macro_line_count < TMT_MACRO_LINE_MAX) {
    tmt_macro_line *dst = &sum->macro_lines[sum->macro_line_count++];
    snprintf(dst->file, sizeof(dst->file), "%s", file);
    dst->line = line;
    dst->count = count;
  } else {
    sum->macro_line_overflow++;
  }
}

void tmt_scan_summary_add(tmt_scan_summary *sum, const char *rel_path, const tmt_site_list *sites,
                          const char *const *cc_args, int cc_argc) {
  char args[sizeof(sum->parser_args)];
  join_args(cc_args, cc_argc, args, sizeof(args));
  summary_add_counts(sum, rel_path, args, sites->parse_errors, sites->skipped_out_of_range,
                     sites->skipped_profile, sites->skipped_macro, sites->skipped_const_ctx,
                     sites->skipped_unsupported_type);
  for (uint32_t i = 0; i < sites->parse_diag_count && i < TMT_SCAN_DIAG_MAX; i++) {
    unsigned regions, files;
    const char *first;
    summary_add_diag(sum, sites->parse_diags[i]);
    /* A file scanned directly: tmt_scan_summary_warn speaks for the records of a build only */
    if (parse_openmp_note(sites->parse_diags[i], &regions, &files, &first)) warn_openmp(sites->parse_diags[i], stderr);
  }
  for (size_t i = 0; i < sites->macro_line_count; i++) {
    summary_add_macro_line(sum, sites->macro_lines[i].file, sites->macro_lines[i].line,
                           sites->macro_lines[i].count);
  }
}

int tmt_scan_record_write(const char *workdir, uint64_t build_id, const char *abs_path, const char *rel_path,
                          const tmt_site_list *sites, const char *const *cc_args, int cc_argc) {
  char dir[1024];
  snprintf(dir, sizeof(dir), "%s/scan", workdir);
  tmt_mkdir_p(dir);

  /* One record per distinct compile of a source: the same file compiled with other flags, or from
     another directory (relative -I), can parse differently, and a clean parse must not erase the
     record of a failed one */
  tmt_strbuf key;
  sb_init(&key);
  sb_append_str(&key, abs_path);
  char cwd[4096];
  if (getcwd(cwd, sizeof(cwd))) {
    sb_append(&key, "\x1e", 1);
    sb_append_str(&key, cwd);
  }
  for (int i = 0; i < cc_argc; i++) {
    sb_append(&key, "\x1f", 1);
    sb_append_str(&key, cc_args[i]);
  }
  char key_sha[65];
  tmt_sha256_hex((const uint8_t *)key.data, key.len, key_sha);
  sb_free(&key);
  char path[1280];
  snprintf(path, sizeof(path), "%s/%s.tsv", dir, key_sha);

  char rel_clean[512];
  char args[1024];
  copy_one_line(rel_clean, sizeof(rel_clean), rel_path);
  join_args(cc_args, cc_argc, args, sizeof(args));

  tmt_strbuf sb;
  sb_init(&sb);
  sb_appendf(&sb, "SCAN\t%016" PRIx64 "\t%s\n", build_id, rel_clean);
  sb_appendf(&sb, "COUNTS\t%zu\t%u\t%u\t%u\t%u\t%u\t%u\n",
             sites->count, sites->parse_errors, sites->skipped_out_of_range, sites->skipped_profile,
             sites->skipped_macro, sites->skipped_const_ctx, sites->skipped_unsupported_type);
  sb_appendf(&sb, "ARGS\t%s\n", args);
  for (uint32_t i = 0; i < sites->parse_diag_count && i < TMT_SCAN_DIAG_MAX; i++) {
    char diag[TMT_SCAN_DIAG_LEN];
    copy_one_line(diag, sizeof(diag), sites->parse_diags[i]);
    sb_appendf(&sb, "DIAG\t%s\n", diag);
  }
  int rc = tmt_write_file_atomic(path, sb.data ? sb.data : "", sb.len);
  sb_free(&sb);
  return rc;
}

/* Parse one record; ignores records from other builds and malformed input */
static void load_one_record(char *buf, uint64_t build_id, tmt_scan_summary *sum, tmt_strbuf *paths) {
  bool accepted = false;
  bool counted = false;
  char rel[512] = {0};
  char args[1024] = {0};
  unsigned n_sites = 0, parse_errors = 0, out_of_range = 0, prof = 0, macro = 0, constctx = 0, unsup = 0;
  char *diags[TMT_SCAN_DIAG_MAX];
  uint32_t n_diags = 0;

  char *line = buf;
  while (line && *line) {
    char *eol = strchr(line, '\n');
    if (eol) *eol = '\0';
    if (strncmp(line, "SCAN\t", 5) == 0) {
      unsigned long long bid = 0;
      char *tab = strchr(line + 5, '\t');
      if (tab && sscanf(line + 5, "%llx", &bid) == 1 && (uint64_t)bid == build_id) {
        accepted = true;
        snprintf(rel, sizeof(rel), "%s", tab + 1);
      }
    } else if (accepted && strncmp(line, "COUNTS\t", 7) == 0) {
      counted = sscanf(line + 7, "%u\t%u\t%u\t%u\t%u\t%u\t%u",
                       &n_sites, &parse_errors, &out_of_range, &prof, &macro, &constctx, &unsup) == 7;
    } else if (accepted && strncmp(line, "ARGS\t", 5) == 0) {
      snprintf(args, sizeof(args), "%s", line + 5);
    } else if (accepted && strncmp(line, "DIAG\t", 5) == 0 && n_diags < TMT_SCAN_DIAG_MAX) {
      diags[n_diags++] = line + 5;
    }
    line = eol ? eol + 1 : NULL;
  }
  if (!counted) return; /* COUNTS is only read after an accepted SCAN line */
  if (paths) sb_append(paths, rel, strlen(rel) + 1);
  summary_add_counts(sum, rel, args, parse_errors, out_of_range, prof, macro, constctx, unsup);
  for (uint32_t i = 0; i < n_diags; i++) summary_add_diag(sum, diags[i]);
}

static int cmp_name(const void *a, const void *b) {
  return strcmp(*(const char *const *)a, *(const char *const *)b);
}

void tmt_scan_records_load(const char *workdir, uint64_t build_id, tmt_scan_summary *sum) {
  tmt_scan_records_load_paths(workdir, build_id, sum, NULL);
}

void tmt_scan_records_load_paths(const char *workdir, uint64_t build_id, tmt_scan_summary *sum, tmt_strbuf *paths) {
  char dir[1024];
  snprintf(dir, sizeof(dir), "%s/scan", workdir);
  DIR *d = opendir(dir);
  if (!d) return;

  /* Sort record names so the reported diagnostics do not depend on readdir order */
  char **names = NULL;
  size_t count = 0, cap = 0;
  struct dirent *de;
  while ((de = readdir(d)) != NULL) {
    size_t nl = strlen(de->d_name);
    if (nl < 5 || strcmp(de->d_name + nl - 4, ".tsv") != 0) continue;
    if (count == cap) {
      size_t ncap = cap ? cap * 2 : 64;
      char **grown = (char **)realloc(names, ncap * sizeof(char *));
      if (!grown) break;
      names = grown;
      cap = ncap;
    }
    char *copy = strdup(de->d_name);
    if (!copy) break;
    names[count++] = copy;
  }
  closedir(d);
  if (count > 1) qsort(names, count, sizeof(char *), cmp_name);

  for (size_t i = 0; i < count; i++) {
    char path[1400];
    snprintf(path, sizeof(path), "%s/%s", dir, names[i]);
    /* The work directory may be reused or shared: only plain, record-sized files are read */
    struct stat st;
    size_t len = 0;
    char *buf = NULL;
    if (lstat(path, &st) == 0 && S_ISREG(st.st_mode) && st.st_size <= SCAN_RECORD_MAX_BYTES) {
      buf = tmt_read_file(path, &len);
    }
    if (buf) {
      load_one_record(buf, build_id, sum, paths);
      free(buf);
    }
    free(names[i]);
  }
  free(names);
}

void tmt_scan_summary_warn(const tmt_scan_summary *sum, FILE *fp) {
  uint32_t note = openmp_note_index(sum);
  if (note < sum->diag_count) warn_openmp(sum->diags[note], fp);
  if (sum->parse_error_files == 0) return;
  fprintf(fp, "[tmtc] warning: libclang reported %u parse error(s) in %u target file(s) (results may be partial)\n",
          sum->parse_errors, sum->parse_error_files);
  for (uint32_t i = 0; i < sum->diag_count; i++) {
    if (i != note) fprintf(fp, "[tmtc]   %s\n", sum->diags[i]);
  }
  if (sum->parse_errors > error_diag_count(sum)) {
    fprintf(fp, "[tmtc]   ... %u more\n", sum->parse_errors - error_diag_count(sum));
  }
  if (sum->args_from_error_file) {
    fprintf(fp, "[tmtc]   parser arguments for '%s': %s\n", sum->args_file,
            sum->parser_args[0] ? sum->parser_args : "(none)");
  }
}

bool tmt_scan_summary_notable(const tmt_scan_summary *sum, uint32_t total_mutants) {
  return sum->unscanned_count || sum->parse_error_files > 0 || openmp_regions(sum) > 0 || (total_mutants == 0 && sum->files_scanned > 0);
}

void tmt_scan_summary_text(const tmt_scan_summary *sum, uint32_t total_mutants, tmt_strbuf *out) {
  if (!tmt_scan_summary_notable(sum, total_mutants)) return;
  if (sum->unscanned_count) {
    sb_appendf(out, "  %u explicit C target(s) without a scan record. Rebuild through CC or use --source-only with --parse-arg.\n",
               sum->unscanned_count);
    for (uint32_t i = 0; i < sum->unscanned_count && i < 16; i++)
      sb_appendf(out, "  not scanned: %s\n", sum->unscanned_files[i]);
  }
  sb_appendf(out, "scan: %u file(s) parsed, %u with libclang parse errors (%u error(s))\n",
             sum->files_scanned, sum->parse_error_files, sum->parse_errors);
  for (uint32_t i = 0; i < sum->diag_count; i++) {
    sb_appendf(out, "  %s: %s\n", i == openmp_note_index(sum) ? "not mutated" : "parse error", sum->diags[i]);
  }
  if (sum->parse_errors > error_diag_count(sum)) {
    sb_appendf(out, "  ... %u more parse error(s)\n", sum->parse_errors - error_diag_count(sum));
  }
  if (total_mutants == 0) {
    if (sum->parse_error_files > 0) {
      sb_append_str(out, "  no mutants: target source could not be fully parsed (not the same as \"no applicable rule\")\n");
    } else if (openmp_regions(sum) > 0) {
      sb_append_str(out, "  no mutants: OpenMP regions were not scanned (not the same as \"no applicable rule\")\n");
    } else {
      sb_append_str(out, "  no mutants: source parsed cleanly but no mutation rule produced a candidate in scope\n");
    }
  }
  sb_appendf(out,
             "  candidates not mutated: %u outside --lines/--since range, %u need a wider profile (--full), "
             "%u macro-generated, %u in constant context, %u unsupported type\n",
             sum->out_of_range, sum->skipped_profile, sum->skipped_macro,
             sum->skipped_const_ctx, sum->skipped_unsupported_type);
  if (sum->filtered_by_rule > 0 || sum->filtered_by_selection > 0) {
    sb_appendf(out, "  mutants filtered out: %u by rule filters, %u by --candidate/--candidates-from/--shard\n",
               sum->filtered_by_rule, sum->filtered_by_selection);
  }
  if (sum->args_file[0]) {
    sb_appendf(out, "  parser arguments for '%s': %s\n", sum->args_file,
               sum->parser_args[0] ? sum->parser_args : "(none)");
  }
}

void tmt_scan_summary_json(const tmt_scan_summary *sum, tmt_strbuf *out) {
  sb_appendf(out,
             "{\"files_scanned\":%u,\"parse_error_files\":%u,\"parse_errors\":%u,"
             "\"out_of_range\":%u,\"needs_wider_profile\":%u,\"macro_generated\":%u,"
             "\"constant_context\":%u,\"unsupported_type\":%u,"
             "\"filtered_by_rule\":%u,\"filtered_by_selection\":%u,\"diagnostics\":[",
             sum->files_scanned, sum->parse_error_files, sum->parse_errors,
             sum->out_of_range, sum->skipped_profile, sum->skipped_macro,
             sum->skipped_const_ctx, sum->skipped_unsupported_type,
             sum->filtered_by_rule, sum->filtered_by_selection);
  for (uint32_t i = 0; i < sum->diag_count; i++) {
    if (i > 0) sb_append(out, ",", 1);
    sb_append_json_escaped(out, sum->diags[i]);
  }
  for (size_t off = 0; off < sum->selection_diags.len;) {
    const char *msg = sum->selection_diags.data + off;
    if (off || sum->diag_count) sb_append_str(out, ",");
    sb_append_json_escaped(out, msg);
    off += strlen(msg) + 1;
  }
  sb_append_str(out, "],\"parser_args_file\":");
  sb_append_json_escaped(out, sum->args_file);
  sb_append_str(out, ",\"parser_args\":");
  sb_append_json_escaped(out, sum->parser_args);
  if (openmp_regions(sum) > 0) sb_appendf(out, ",\"openmp_regions_not_scanned\":%u", openmp_regions(sum));
  if (sum->macro_line_count > 0) {
    sb_append_str(out, ",\"macro_generated_lines\":[");
    for (uint32_t i = 0; i < sum->macro_line_count; i++) {
      if (i) sb_append_str(out, ",");
      sb_append_str(out, "{\"file\":");
      sb_append_json_escaped(out, sum->macro_lines[i].file);
      sb_appendf(out, ",\"line\":%u,\"count\":%u}", sum->macro_lines[i].line, sum->macro_lines[i].count);
    }
    sb_append_str(out, "]");
    if (sum->macro_line_overflow > 0) {
      sb_appendf(out, ",\"macro_generated_lines_omitted\":%u", sum->macro_line_overflow);
    }
  }
  if (sum->unscanned_count) {
    sb_appendf(out, ",\"unscanned_count\":%u,\"unscanned_files\":[", sum->unscanned_count);
    for (uint32_t i = 0; i < sum->unscanned_count && i < 16; i++) {
      if (i) sb_append_str(out, ",");
      sb_append_json_escaped(out, sum->unscanned_files[i]);
    }
    sb_append_str(out, "]");
  }
  sb_append_str(out, "}");
}
