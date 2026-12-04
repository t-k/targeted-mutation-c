#define _POSIX_C_SOURCE 200809L
#define _XOPEN_SOURCE 700
#ifdef __APPLE__
#define _DARWIN_C_SOURCE
#endif

#include "tmt_internal.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

static void iso_rm_rf(const char *dir) {
  struct stat dst;
  if (lstat(dir, &dst) != 0 || !S_ISDIR(dst.st_mode)) return;
  DIR *d = opendir(dir);
  if (!d) return;
  struct dirent *de;
  while ((de = readdir(d)) != NULL) {
    if (strcmp(de->d_name, ".") == 0 || strcmp(de->d_name, "..") == 0) continue;
    char p[1280];
    int pn = snprintf(p, sizeof(p), "%s/%s", dir, de->d_name);
    if (pn <= 0 || (size_t)pn >= sizeof(p)) continue;
    struct stat st;
    if (lstat(p, &st) == 0 && S_ISDIR(st.st_mode)) iso_rm_rf(p);
    else unlink(p);
  }
  closedir(d);
  rmdir(dir);
}

static int run_cp(const char *src, const char *dst) {
  pid_t pid = fork();
  if (pid < 0) return -1;
  if (pid == 0) {
    int devnull = open("/dev/null", O_WRONLY);
    if (devnull >= 0) { dup2(devnull, 2); close(devnull); }
#ifdef __APPLE__
    execl("/bin/cp", "cp", "-c", "-R", src, dst, (char *)NULL);
#else
    execl("/bin/cp", "cp", "-R", src, dst, (char *)NULL);
#endif
    _exit(127);
  }
  int status = 0;
  while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
  if (WIFEXITED(status) && WEXITSTATUS(status) == 0) return 0;

  /* Fallback without -c if filesystem does not support APFS clonefile */
  pid = fork();
  if (pid < 0) return -1;
  if (pid == 0) {
    execl("/bin/cp", "cp", "-R", src, dst, (char *)NULL);
    _exit(127);
  }
  while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
  return (WIFEXITED(status) && WEXITSTATUS(status) == 0) ? 0 : -1;
}

static int clone_project_isolated(const char *abs_proj, const char *iso_dir) {
  if (tmt_mkdir_p(iso_dir) != 0) return -1;
  DIR *d = opendir(abs_proj);
  if (!d) return -1;
  struct dirent *de;
  int rc = 0;
  while ((de = readdir(d)) != NULL) {
    const char *name = de->d_name;
    if (strcmp(name, ".") == 0 || strcmp(name, "..") == 0) continue;
    if (strcmp(name, ".tmt-c-work") == 0 || strcmp(name, ".worktree") == 0) continue;
    char src[1280], dst[1280];
    int sn = snprintf(src, sizeof(src), "%s/%s", abs_proj, name);
    int dn = snprintf(dst, sizeof(dst), "%s/%s", iso_dir, name);
    if (sn <= 0 || (size_t)sn >= sizeof(src) || dn <= 0 || (size_t)dn >= sizeof(dst)) continue;

    /* Symlink heavy read-only directories so cloning stays instant */
    if (strcmp(name, ".git") == 0 || strcmp(name, "node_modules") == 0) {
      if (symlink(src, dst) != 0) { rc = -1; break; }
    } else {
      if (run_cp(src, dst) != 0) { rc = -1; break; }
    }
  }
  closedir(d);
  return rc;
}

static char *git_show_file(const char *abs_proj, const char *rev, const char *rel_path, size_t *out_len) {
  char cmd[2048];
  snprintf(cmd, sizeof(cmd), "git -C '%s' show '%s:%s' 2>/dev/null", abs_proj, rev, rel_path);
  FILE *fp = popen(cmd, "r");
  if (!fp) return NULL;
  tmt_strbuf sb;
  sb_init(&sb);
  char buf[4096];
  size_t n;
  while ((n = fread(buf, 1, sizeof(buf), fp)) > 0) sb_append(&sb, buf, n);
  int st = pclose(fp);
  if (st != 0) { sb_free(&sb); return NULL; }
  if (out_len) *out_len = sb.len;
  return sb.data;
}

int tmt_git_apply_since(tmt_config *cfg, const char *abs_proj,
                        tmt_mutant_list *undo_mutants, char *err, size_t err_cap) {
  if (!cfg->since_rev[0]) return 0;

  /* Reject shell metacharacters in rev */
  for (const char *p = cfg->since_rev; *p; p++) {
    if (*p == '\'' || *p == ';' || *p == '&' || *p == '|' || *p == '$' || *p == '`') {
      snprintf(err, err_cap, "invalid characters in --since revision '%s'", cfg->since_rev);
      return -1;
    }
  }

  char cmd[1024];
  snprintf(cmd, sizeof(cmd), "git -C '%s' diff -U0 --no-color '%s' -- '*.c' 2>/dev/null",
           abs_proj, cfg->since_rev);
  FILE *fp = popen(cmd, "r");
  if (!fp) {
    snprintf(err, err_cap, "failed to invoke git diff for --since '%s'", cfg->since_rev);
    return -1;
  }

  bool had_explicit_includes = (cfg->include_count > 0);
  char cur_file[512] = {0};
  char seen_files[32][512];
  int seen_count = 0;

  char line[2048];
  while (fgets(line, sizeof(line), fp)) {
    if (strncmp(line, "+++ b/", 6) == 0) {
      char *nl = strchr(line + 6, '\n');
      if (nl) *nl = '\0';
      snprintf(cur_file, sizeof(cur_file), "%s", line + 6);
      bool dup = false;
      for (int i = 0; i < seen_count; i++) {
        if (strcmp(seen_files[i], cur_file) == 0) { dup = true; break; }
      }
      if (!dup && seen_count < 32) {
        snprintf(seen_files[seen_count++], 512, "%s", cur_file);
        if (!had_explicit_includes && cfg->include_count < 16) {
          snprintf(cfg->include_globs[cfg->include_count++], 256, "%s", cur_file);
        }
        if (cfg->undo_changes && undo_mutants) {
          tmt_mutant m;
          memset(&m, 0, sizeof(m));
          m.rule = TMT_RULE_PR_REVERT;
          m.uses_source_replay = 1;
          m.probe_eligible = 0;
          m.line = 1;
          m.col = 1;
          snprintf(m.file, sizeof(m.file), "%s", cur_file);
          snprintf(m.enclosing_fn, sizeof(m.enclosing_fn), "<file>");
          snprintf(m.original, sizeof(m.original), "current %s", cur_file);
          snprintf(m.replacement, sizeof(m.replacement), "revert to %s", cfg->since_rev);
          snprintf(m.description, sizeof(m.description), "revert %s to %s", cur_file, cfg->since_rev);
          tmt_compute_mutant_id(m.file, m.enclosing_fn, m.original, 1, "pr-revert", m.replacement, m.id);
          tmt_mutant_list_push(undo_mutants, &m);
        }
      }
    } else if (strncmp(line, "@@ ", 3) == 0 && cur_file[0]) {
      const char *plus = strchr(line, '+');
      if (plus) {
        unsigned first = 0, count = 1;
        if (sscanf(plus + 1, "%u,%u", &first, &count) == 2 ||
            sscanf(plus + 1, "%u", &first) == 1) {
          if (count > 0 && cfg->line_range_count < 32) {
            tmt_line_range *r = &cfg->line_ranges[cfg->line_range_count++];
            snprintf(r->path, sizeof(r->path), "%s", cur_file);
            r->first = first;
            r->last = first + count - 1;
          }
        }
      }
    }
  }
  pclose(fp);

  /* Also include untracked .c files */
  snprintf(cmd, sizeof(cmd), "git -C '%s' ls-files --others --exclude-standard -- '*.c' 2>/dev/null", abs_proj);
  fp = popen(cmd, "r");
  if (fp) {
    while (fgets(line, sizeof(line), fp)) {
      char *nl = strchr(line, '\n');
      if (nl) *nl = '\0';
      if (!line[0]) continue;
      if (!had_explicit_includes && cfg->include_count < 16) {
        snprintf(cfg->include_globs[cfg->include_count++], 256, "%s", line);
      }
    }
    pclose(fp);
  }
  return 0;
}

int tmt_source_replay_mutant(const tmt_config *cfg, const char *abs_proj, const char *workdir,
                             size_t trial_idx, double timeout_sec, const tmt_mutant *m,
                             uint32_t *out_verdict, char out_evidence[32], char out_detail[256]) {
  char iso_dir[1280];
  snprintf(iso_dir, sizeof(iso_dir), "%s/iso-%zu", workdir, trial_idx);
  if (clone_project_isolated(abs_proj, iso_dir) != 0) {
    *out_verdict = TMT_V_ERROR;
    snprintf(out_evidence, 32, "source-replay");
    snprintf(out_detail, 256, "failed to create isolated workspace");
    return -1;
  }

  char target_path[1536];
  snprintf(target_path, sizeof(target_path), "%s/%s", iso_dir, m->file);

  int patch_rc = -1;
  if (m->rule == TMT_RULE_PR_REVERT) {
    size_t old_len = 0;
    char *old_src = git_show_file(abs_proj, cfg->since_rev, m->file, &old_len);
    if (old_src) {
      patch_rc = tmt_write_file_atomic(target_path, old_src, old_len);
      free(old_src);
    }
  } else {
    size_t slen = 0;
    char *src = tmt_read_file(target_path, &slen);
    if (src) {
      char *mut_src = NULL;
      size_t mut_len = 0;
      if (tmt_apply_single_source_mutant(src, slen, m, &mut_src, &mut_len) == 0) {
        patch_rc = tmt_write_file_atomic(target_path, mut_src, mut_len);
        free(mut_src);
      }
      free(src);
    }
  }

  if (patch_rc != 0) {
    iso_rm_rf(iso_dir);
    *out_verdict = TMT_V_NON_VIABLE;
    snprintf(out_evidence, 32, "source-replay");
    snprintf(out_detail, 256, "failed to apply source patch");
    return 0;
  }

  /* Build uninstrumented mutated source in isolated workspace */
  const char *real_cc = getenv("TMT_REAL_CC");
  if (!real_cc || !real_cc[0]) {
#ifdef __APPLE__
    real_cc = "/usr/bin/clang";
#else
    real_cc = "cc";
#endif
  }
  char env_cc[512];
  snprintf(env_cc, sizeof(env_cc), "CC=%s", real_cc);
  const char *benv[] = { env_cc, NULL };

  tmt_proc_result bres;
  tmt_runner_exec(cfg->build_cmd, iso_dir, benv, cfg->build_timeout_sec, cfg->kill_grace_sec, false, &bres);
  if (bres.exit_code != 0 || bres.timed_out) {
    iso_rm_rf(iso_dir);
    *out_verdict = TMT_V_NON_VIABLE;
    snprintf(out_evidence, 32, "source-replay");
    snprintf(out_detail, 256, "source mutant did not compile (exit=%d)", bres.exit_code);
    return 0;
  }

  /* Run test suite against mutated binary */
  const char *tenv[] = { NULL };
  tmt_proc_result tres;
  tmt_runner_exec(cfg->test_cmd, iso_dir, tenv, timeout_sec, cfg->kill_grace_sec, cfg->network_none, &tres);
  iso_rm_rf(iso_dir);

  if (tres.timed_out) {
    if (cfg->timeout_as_killed) {
      *out_verdict = TMT_V_KILLED;
      snprintf(out_evidence, 32, "timeout-killed");
    } else {
      *out_verdict = TMT_V_TIMEOUT;
      snprintf(out_evidence, 32, "source-replay");
    }
  } else if (tres.exit_code != 0 || tres.term_sig != 0) {
    *out_verdict = TMT_V_KILLED;
    snprintf(out_evidence, 32, tres.term_sig != 0 ? "replayed-crash" : "source-replay");
  } else {
    *out_verdict = (m->rule == TMT_RULE_PR_REVERT) ? TMT_V_UNTESTED_CHANGE : TMT_V_SOURCE_SURVIVOR;
    snprintf(out_evidence, 32, "source-replay");
  }
  return 0;
}
