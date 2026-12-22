#define _POSIX_C_SOURCE 200809L
#define _XOPEN_SOURCE 700
#ifdef __APPLE__
#define _DARWIN_C_SOURCE
#endif

#include "tmt_internal.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#ifdef __APPLE__
#include <sys/clonefile.h>
#endif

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

/* Execute command via argv array without shell interpolation; capture stdout */
static char *exec_capture_argv(char *const *argv, size_t *out_len, int *out_exit) {
  int pfd[2];
  tmt_runner_spawn_lock();
  if (pipe(pfd) != 0) {
    tmt_runner_spawn_unlock();
    if (out_exit) *out_exit = -1;
    return NULL;
  }
  /* A command another worker starts must not hold the write end, or reading here waits for it */
  fcntl(pfd[0], F_SETFD, FD_CLOEXEC);
  fcntl(pfd[1], F_SETFD, FD_CLOEXEC);
  pid_t pid = fork();
  if (pid != 0) tmt_runner_spawn_unlock();
  if (pid < 0) { close(pfd[0]); close(pfd[1]); if (out_exit) *out_exit = -1; return NULL; }
  if (pid == 0) {
    close(pfd[0]);
    dup2(pfd[1], STDOUT_FILENO);
    close(pfd[1]);
    int devnull = open("/dev/null", O_WRONLY);
    if (devnull >= 0) { dup2(devnull, STDERR_FILENO); close(devnull); }
    execvp(argv[0], argv);
    _exit(127);
  }
  close(pfd[1]);
  tmt_strbuf sb;
  sb_init(&sb);
  char buf[4096];
  ssize_t n;
  bool short_read = false; /* out of memory or a read error: a partial output is no output */
  for (;;) {
    n = read(pfd[0], buf, sizeof(buf));
    if (n < 0 && errno == EINTR) continue;
    if (n < 0) short_read = true;
    if (n <= 0) break;
    if (!short_read && sb_append(&sb, buf, (size_t)n) != 0) short_read = true;
  }
  close(pfd[0]);
  int status = 0;
  while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
  int ec = WIFEXITED(status) ? WEXITSTATUS(status) : 128;
  if (ec == 0 && short_read) ec = 125;
  if (out_exit) *out_exit = ec;
  if (ec != 0) { sb_free(&sb); return NULL; }
  if (out_len) *out_len = sb.len;
  return sb.data ? sb.data : strdup("");
}

static int wait_cp_child(pid_t pid) {
  int status = 0;
  bool sent_term = false;
  double term_at = 0.0;
  for (;;) {
    siginfo_t si;
    memset(&si, 0, sizeof(si));
    int wid = waitid(P_PID, (id_t)pid, &si, WEXITED | WNOHANG | WNOWAIT);
    if (wid == 0 && si.si_pid == pid) {
      if (sent_term || tmt_runner_interrupted(NULL)) {
        kill(-pid, SIGKILL);
      }
      while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
      if (tmt_runner_interrupted(NULL)) return -1;
      return (WIFEXITED(status) && WEXITSTATUS(status) == 0) ? 0 : -1;
    } else if (wid < 0 && errno == ECHILD) {
      return -1;
    }
    if (tmt_runner_interrupted(NULL)) {
      double now = tmt_now_sec();
      if (!sent_term) {
        kill(-pid, SIGTERM);
        sent_term = true;
        term_at = now;
      } else if ((now - term_at) >= 0.1) {
        kill(-pid, SIGKILL);
        while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
        return -1;
      }
    }
    poll(NULL, 0, 20);
  }
}

/* Copies keep modification times (-p): the build outputs must stay older than the mutated source
   (see wait_past_outputs_built_second) */
static int run_cp(const char *src, const char *dst) {
  if (tmt_runner_interrupted(NULL)) return -1;
#ifdef __APPLE__
  /* Zero-fork APFS CoW clonefile(2) syscall preserving symlinks (CLONE_NOFOLLOW) */
  if (clonefile(src, dst, CLONE_NOFOLLOW) == 0) return 0;
  if (tmt_runner_interrupted(NULL)) return -1;
#endif
  tmt_runner_spawn_lock();
  pid_t pid = fork();
  if (pid != 0) tmt_runner_spawn_unlock();
  if (pid < 0) return -1;
  if (pid == 0) {
    setpgid(0, 0);
    int devnull = open("/dev/null", O_WRONLY);
    if (devnull >= 0) { dup2(devnull, STDERR_FILENO); close(devnull); }
#ifdef __APPLE__
    execl("/bin/cp", "cp", "-c", "-Rp", src, dst, (char *)NULL);
#else
    execl("/bin/cp", "cp", "--reflink=auto", "-Rp", src, dst, (char *)NULL);
#endif
    _exit(127);
  }
  setpgid(pid, pid);
  if (wait_cp_child(pid) == 0) return 0;
  if (tmt_runner_interrupted(NULL)) return -1;

  tmt_runner_spawn_lock();
  pid = fork();
  if (pid != 0) tmt_runner_spawn_unlock();
  if (pid < 0) return -1;
  if (pid == 0) {
    setpgid(0, 0);
    execl("/bin/cp", "cp", "-Rp", src, dst, (char *)NULL);
    _exit(127);
  }
  setpgid(pid, pid);
  return wait_cp_child(pid);
}

/* Always left out of the copy: version control, tmtc's work directory and directories that hold
   other worktrees (each a full checkout with its own build outputs) */
static const char *const k_default_clone_excludes[] = { ".git", ".tmt-c-work", ".worktree", ".claude/worktrees", NULL };
#define DEFAULT_CLONE_EXCLUDE_COUNT ((int)(sizeof(k_default_clone_excludes) / sizeof(k_default_clone_excludes[0])) - 1)
/* Room for every default, the work directory, the commands' TMPDIRs and the maximum number of
   --clone-exclude */
#define CLONE_EXCLUDE_TOTAL (DEFAULT_CLONE_EXCLUDE_COUNT + 1 + TMT_CLONE_EXCLUDE_MAX)

typedef struct {
  char items[CLONE_EXCLUDE_TOTAL][TMT_CLONE_EXCLUDE_LEN];
  int count;
  int work_idx; /* the work directory's entry, or -1 */
  bool fold_case; /* the project lives on a case-insensitive volume (APFS and HFS+ by default) */
} clone_exclude_set;

static int exclude_relation(const clone_exclude_set *set, const char *rel) {
  return tmt_clone_exclude_relation(rel, (const char (*)[TMT_CLONE_EXCLUDE_LEN])set->items, set->count,
                                    set->fold_case);
}

/* Defaults, the work directory when it lies inside the project, then --clone-exclude. Fails when
   the work directory is the project itself or a path inside it that cannot be excluded (the copy
   would then be cloned into itself). */
static int build_clone_excludes(const tmt_config *cfg, const char *abs_proj, const char *workdir,
                                clone_exclude_set *set) {
  set->count = 0;
  set->work_idx = -1;
  set->fold_case = false;
#ifdef _PC_CASE_SENSITIVE
  set->fold_case = pathconf(abs_proj, _PC_CASE_SENSITIVE) == 0;
#endif
  for (const char *const *d = k_default_clone_excludes; *d; d++) {
    snprintf(set->items[set->count++], TMT_CLONE_EXCLUDE_LEN, "%s", *d);
  }
  char abs_work[PATH_MAX];
  size_t pl = strlen(abs_proj);
  if (realpath(workdir, abs_work) && strncmp(abs_work, abs_proj, pl) == 0 &&
      (abs_work[pl] == '/' || abs_work[pl] == '\0')) {
    char norm[TMT_CLONE_EXCLUDE_LEN], why[256];
    if (abs_work[pl] == '\0' ||
        tmt_clone_exclude_normalize(abs_work + pl + 1, norm, sizeof(norm), why, sizeof(why)) != 0) {
      return -1;
    }
    set->work_idx = set->count;
    memcpy(set->items[set->count++], norm, strlen(norm) + 1);
  }
  for (int i = 0; i < cfg->clone_exclude_count; i++) {
    snprintf(set->items[set->count++], TMT_CLONE_EXCLUDE_LEN, "%s", cfg->clone_excludes[i]);
  }
  return 0;
}

/* Give a directory created entry by entry the mode and times `cp -Rp` would have kept */
static void copy_dir_attributes(const char *dst, const struct stat *st) {
  (void)chmod(dst, st->st_mode & 07777);
  struct timespec times[2];
#ifdef __APPLE__
  times[0] = st->st_atimespec;
  times[1] = st->st_mtimespec;
#else
  times[0] = st->st_atim;
  times[1] = st->st_mtim;
#endif
  (void)utimensat(AT_FDCWD, dst, times, AT_SYMLINK_NOFOLLOW);
}

/* dir + "/" + name into out; false when it does not fit (a negative count does not either) */
static bool join_path(char *out, size_t cap, const char *dir, const char *name) {
  int n = dir[0] ? snprintf(out, cap, "%s/%s", dir, name) : snprintf(out, cap, "%s", name);
  return (size_t)n < cap;
}

/* Clone src_dir (project path rel_dir, "" for the root) into the existing dst_dir. Entries without
   an exclusion at or below them are cloned whole; directories that contain one are copied entry by
   entry so the excluded paths are left out. */
static int clone_dir_filtered(int fd, const char *src_dir, const char *dst_dir, const char *rel_dir,
                              const clone_exclude_set *set) {
  /* Entries are examined and opened relative to the directory descriptor, opened without
     following links: a build replacing a directory with a symbolic link meanwhile must not make
     the copy follow it out of the project. fd is consumed. */
  DIR *d = fdopendir(fd);
  if (!d) { close(fd); return -1; }
  struct dirent *de;
  int rc = 0;
  while ((de = readdir(d)) != NULL) {
    if (tmt_runner_interrupted(NULL)) { rc = -1; break; }
    const char *name = de->d_name;
    if (strcmp(name, ".") == 0 || strcmp(name, "..") == 0) continue;
    char rel[PATH_MAX], src[PATH_MAX], dst[PATH_MAX];
    if (!join_path(rel, sizeof(rel), rel_dir, name) || !join_path(src, sizeof(src), src_dir, name) ||
        !join_path(dst, sizeof(dst), dst_dir, name)) {
      rc = -1;
      break;
    }
    int relation = exclude_relation(set, rel);
    if (relation == TMT_CLONE_SKIP) continue;
    struct stat st;
    if (relation == TMT_CLONE_DESCEND && fstatat(dirfd(d), name, &st, AT_SYMLINK_NOFOLLOW) == 0 &&
        S_ISDIR(st.st_mode)) {
      int sub_fd = openat(dirfd(d), name, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
      if (sub_fd < 0 || mkdir(dst, 0700) != 0) {
        if (sub_fd >= 0) close(sub_fd);
        rc = -1;
        break;
      }
      int sub_rc = clone_dir_filtered(sub_fd, src, dst, rel, set);
      copy_dir_attributes(dst, &st);
      if (sub_rc != 0) { rc = -1; break; }
      continue;
    }
#ifdef __APPLE__
    if (clonefileat(dirfd(d), name, AT_FDCWD, dst, CLONE_NOFOLLOW) == 0) continue;
#endif
    if (run_cp(src, dst) != 0) { rc = -1; break; }
  }
  closedir(d);
  return rc;
}

/* The path after "+++ " in a diff header (fixed "b/" prefix): 1 with the path, 0 for /dev/null,
   -1 for what cannot be read. Git quotes a name with special characters C-style and ends a name
   holding a space with a tab. */
static int diff_header_path(const char *s, char *out, size_t cap) {
  if (strcmp(s, "/dev/null") == 0) return 0;
  size_t o = 0;
  if (s[0] == '"') {
    const char *p = s + 1;
    if (strncmp(p, "b/", 2) != 0) return -1;
    p += 2;
    for (; *p && *p != '"'; p++) {
      char c = *p;
      if (c == '\\') {
        p++;
        if (*p >= '0' && *p <= '7') {
          int v = 0;
          for (int k = 0; k < 3 && *p >= '0' && *p <= '7'; k++, p++) v = v * 8 + (*p - '0');
          p--;
          c = (char)v;
        } else if (*p == 'n') c = '\n';
        else if (*p == 't') c = '\t';
        else if (*p == '"' || *p == '\\') c = *p;
        else if (*p == 'a') c = '\a';
        else if (*p == 'b') c = '\b';
        else if (*p == 'f') c = '\f';
        else if (*p == 'r') c = '\r';
        else if (*p == 'v') c = '\v';
        else return -1;
      }
      if (o + 1 >= cap) return -1;
      out[o++] = c;
    }
    if (*p != '"') return -1;
  } else {
    if (strncmp(s, "b/", 2) != 0) return -1;
    size_t n = strlen(s + 2);
    if (n > 0 && s[2 + n - 1] == '\t') n--;
    if (n + 1 > cap) return -1;
    memcpy(out, s + 2, n);
    o = n;
  }
  out[o] = '\0';
  return o > 0 ? 1 : -1;
}

/* A changed file's name must reach the scan and tmt-cc unchanged: no newline (the target list is
   line-based) and short enough for a target pattern */
static bool since_name_ok(const char *name) {
  return !strchr(name, '\n') && strlen(name) < 256;
}

/* With target paths given, only the changes under them count toward --since */
static bool since_file_selected(const tmt_config *cfg, const char *abs_proj, const char *rel, bool explicit_includes) {
  if (!explicit_includes) return true;
  for (int i = 0; i < cfg->include_count; i++) {
    if (tmt_path_matches_pattern(abs_proj, cfg->include_globs[i], rel)) return true;
  }
  return false;
}

int tmt_git_apply_since(tmt_config *cfg, const char *abs_proj,
                        tmt_mutant_list *undo_mutants, char *err, size_t err_cap) {
  if (!cfg->since_rev[0]) return 0;

  /* Resolve rev to commit SHA via argv array (no shell interpolation) */
  char rev_arg[256];
  snprintf(rev_arg, sizeof(rev_arg), "%s^{commit}", cfg->since_rev);
  char *rev_argv[] = { "git", "-C", (char *)abs_proj, "rev-parse", "--verify", rev_arg, NULL };
  int ec = 0;
  char *resolved = exec_capture_argv(rev_argv, NULL, &ec);
  if (!resolved || ec != 0) {
    free(resolved);
    snprintf(err, err_cap, "git rev-parse failed for --since '%s'", cfg->since_rev);
    return -1;
  }
  char *nl = strchr(resolved, '\n');
  if (nl) *nl = '\0';
  snprintf(cfg->since_rev, sizeof(cfg->since_rev), "%s", resolved);
  free(resolved);

  /* Fixed prefixes and no external diff, whatever the user's Git configuration (diff.noprefix,
     diff.mnemonicPrefix, diff.external) */
  char *diff_argv[] = { "git", "-C", (char *)abs_proj, "-c", "core.quotepath=false", "diff", "--relative", "-U0", "--no-color",
                        "--no-ext-diff", "--src-prefix=a/", "--dst-prefix=b/", cfg->since_rev, "--", "*.c", "*.h", NULL };
  size_t dlen = 0;
  char *diff_out = exec_capture_argv(diff_argv, &dlen, &ec);
  if (!diff_out || ec != 0) {
    free(diff_out);
    snprintf(err, err_cap, "git diff failed for --since '%s'", cfg->since_rev);
    return -1;
  }

  bool had_explicit_includes = (cfg->include_count > 0);
  char cur_file[512] = {0};
  /* A file or hunk the lists cannot hold is an error: dropping it would leave changed lines out */
  char (*seen_files)[512] = (char (*)[512])calloc(TMT_INCLUDE_MAX, 512);
  int seen_count = 0;
  if (!seen_files) {
    free(diff_out);
    snprintf(err, err_cap, "out of memory reading the diff for --since");
    return -1;
  }
  const char *overflow = NULL;
  int total_matched_files = 0;

  char *line = diff_out;
  bool in_header = false; /* between "diff --git" and the first "@@": "+++ " names the file there,
                             and is an added line starting with "++" in a hunk */
  char new_file[4096]; /* whole, so the target filter applies before the name limit */
  while (line && *line && !overflow) {
    char *eol = strchr(line, '\n');
    if (eol) *eol = '\0';
    bool names_file = false;
    if (strncmp(line, "diff --git ", 11) == 0) {
      in_header = true;
      cur_file[0] = '\0';
    } else if (in_header && strncmp(line, "+++ ", 4) == 0) {
      int pr = diff_header_path(line + 4, new_file, sizeof(new_file));
      if (pr < 0 || (pr > 0 && !since_name_ok(new_file) && since_file_selected(cfg, abs_proj, new_file, had_explicit_includes))) {
        overflow = "names a file this tool cannot take (a newline, or a path of 256 bytes or more)";
      } else if (pr > 0) {
        names_file = true; /* else "/dev/null": a deleted file */
      }
    } else if (strncmp(line, "@@ ", 3) == 0) {
      in_header = false;
    }
    if (names_file && !since_file_selected(cfg, abs_proj, new_file, had_explicit_includes)) {
      /* not among the paths given: neither its file nor its hunks count */
    } else if (names_file) {
      snprintf(cur_file, sizeof(cur_file), "%s", new_file);
      bool dup = false;
      for (int i = 0; i < seen_count; i++) {
        if (strcmp(seen_files[i], cur_file) == 0) { dup = true; break; }
      }
      if (!dup && (seen_count >= TMT_INCLUDE_MAX || (!had_explicit_includes && cfg->include_count >= TMT_INCLUDE_MAX))) {
        overflow = "changes more C files than the 256 a run takes";
      } else if (!dup) {
        snprintf(seen_files[seen_count++], 512, "%s", cur_file);
        total_matched_files++;
        if (!had_explicit_includes) {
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
          snprintf(m.replacement, sizeof(m.replacement), "revert to %.12s", cfg->since_rev);
          snprintf(m.description, sizeof(m.description), "revert %s to %.12s", cur_file, cfg->since_rev);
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
          if (count > 0 && cfg->line_range_count >= TMT_LINE_RANGE_MAX) {
            overflow = "has more changed ranges than the 1024 a run takes";
          } else if (count > 0) {
            tmt_line_range *r = &cfg->line_ranges[cfg->line_range_count++];
            snprintf(r->path, sizeof(r->path), "%s", cur_file);
            r->first = first;
            r->last = first + count - 1;
          }
        }
      }
    }
    line = eol ? eol + 1 : NULL;
  }
  free(diff_out);
  free(seen_files);
  if (overflow) {
    snprintf(err, err_cap, "the diff since --since '%.40s' %s; pass a later revision or target paths to narrow it",
             cfg->since_rev, overflow);
    return -1;
  }

  /* Also include untracked .c and .h files with full-file line range */
  /* -z: names as they are, NUL-separated (otherwise git quotes some) */
  char *untracked_argv[] = { "git", "-C", (char *)abs_proj, "-c", "core.quotepath=false", "ls-files", "-z", "--others", "--exclude-standard", "--", "*.c", "*.h", NULL };
  size_t ut_len = 0;
  char *ut_out = exec_capture_argv(untracked_argv, &ut_len, &ec);
  if (!ut_out || ec != 0) {
    free(ut_out);
    snprintf(err, err_cap, "git ls-files failed for --since (listing untracked C files)");
    return -1;
  }
  {
    char *ul = ut_out;
    char *ut_end = ut_out + ut_len;
    while (ul < ut_end) {
      char *eol = memchr(ul, '\0', (size_t)(ut_end - ul));
      if (!eol) eol = ut_end; /* exec_capture_argv ends the buffer with a NUL past ut_len */
      if (ul[0] && !since_name_ok(ul) && since_file_selected(cfg, abs_proj, ul, had_explicit_includes)) {
        snprintf(err, err_cap, "--since: cannot take the untracked file '%.120s' (a newline or a path of 256 bytes or "
                 "more); rename it or pass target paths", ul);
        free(ut_out);
        return -1;
      }
      if (ul[0] && since_file_selected(cfg, abs_proj, ul, had_explicit_includes)) {
        total_matched_files++;
        if (total_matched_files > TMT_INCLUDE_MAX || (!had_explicit_includes && cfg->include_count >= TMT_INCLUDE_MAX) ||
            cfg->line_range_count >= TMT_LINE_RANGE_MAX) {
          free(ut_out);
          snprintf(err, err_cap, "--since: too many changed and untracked C files (maximum %d files, %d ranges); "
                   "pass target paths to narrow it", TMT_INCLUDE_MAX, TMT_LINE_RANGE_MAX);
          return -1;
        }
        if (!had_explicit_includes) {
          snprintf(cfg->include_globs[cfg->include_count++], 256, "%s", ul);
        }
        {
          tmt_line_range *r = &cfg->line_ranges[cfg->line_range_count++];
          snprintf(r->path, sizeof(r->path), "%s", ul);
          r->first = 1;
          r->last = UINT32_MAX;
        }
      }
      ul = eol + 1;
    }
  }
  free(ut_out);

  /* Empty diff must stay 0 candidates rather than falling back to whole project */
  if (total_matched_files == 0 && !had_explicit_includes) {
    snprintf(cfg->include_globs[cfg->include_count++], 256, "__tmt_empty_since_diff__");
  }
  /* No added line anywhere (a clean tree with target paths, or only deletions): no range would mean
     every line, so one that holds no line */
  if (cfg->line_range_count == 0) {
    tmt_line_range *r = &cfg->line_ranges[cfg->line_range_count++];
    snprintf(r->path, sizeof(r->path), "%s", "__tmt_empty_since_diff__");
    r->first = 1;
    r->last = 0;
  }
  return 0;
}

/* Second in which the project's build outputs were last known to be written (0 = unknown).
   Written before the worker pool starts, read by the workers. */
static time_t g_outputs_built_sec;

void tmt_source_replay_outputs_built(void) {
  g_outputs_built_sec = time(NULL);
}

/* Every replay clones the project together with the baseline's build outputs. Build tools that
   compare modification times in whole seconds (GNU make 3.81, the macOS default) skip the rebuild
   when the mutated source is written in the second those outputs were, and the stale binary then
   passes for a surviving mutant. Mutated sources are therefore written in a later second. */
static void wait_past_outputs_built_second(void) {
  if (g_outputs_built_sec == 0) return;
  struct timespec pause = { 0, 20 * 1000 * 1000 };
  while (time(NULL) <= g_outputs_built_sec) nanosleep(&pause, NULL);
}

/* The copy check rewrites the sources mutants will rewrite (only their times): an incremental build
   then recompiles them as it will for each mutant, instead of passing on outputs cloned from the
   project. Set only around the single-threaded copy check. */
static const char *const *g_touch_files;
static size_t g_touch_count;
static bool g_check_sanitizer;

static void touch_sources_in_copy(const char *iso_dir) {
  if (g_touch_count == 0) return;
  wait_past_outputs_built_second();
  for (size_t i = 0; i < g_touch_count; i++) {
    char path[PATH_MAX];
    if (!join_path(path, sizeof(path), iso_dir, g_touch_files[i])) continue;
    (void)utimensat(AT_FDCWD, path, NULL, AT_SYMLINK_NOFOLLOW);
  }
}

/* Write the mutated source into the copy. On failure sets the verdict (NON_VIABLE when the patch
   cannot be applied, ERROR when the target is unsafe) and returns -1. */
static int apply_mutant_in_copy(const tmt_config *cfg, const char *abs_proj, const char *iso_dir,
                                const tmt_mutant *m, uint32_t *out_verdict, char out_evidence[32],
                                char out_detail[256]) {
  char target_path[1536];
  snprintf(target_path, sizeof(target_path), "%s/%s", iso_dir, m->file);

  /* Verify target path stays strictly inside iso_dir and is a regular file (no .. or symlink escape) */
  char abs_iso[PATH_MAX], abs_target[PATH_MAX];
  struct stat tst;
  if (!realpath(iso_dir, abs_iso) || lstat(target_path, &tst) != 0 || !S_ISREG(tst.st_mode) ||
      !realpath(target_path, abs_target)) {
    *out_verdict = TMT_V_ERROR;
    snprintf(out_evidence, 32, "source-replay");
    snprintf(out_detail, 256, "target path is missing or not a regular file inside isolated workspace");
    return -1;
  }
  size_t isolen = strlen(abs_iso);
  if (strncmp(abs_target, abs_iso, isolen) != 0 || abs_target[isolen] != '/') {
    *out_verdict = TMT_V_ERROR;
    snprintf(out_evidence, 32, "source-replay");
    snprintf(out_detail, 256, "target path escapes isolated workspace");
    return -1;
  }

  wait_past_outputs_built_second();
  int patch_rc = -1;
  if (m->rule == TMT_RULE_PR_REVERT) {
    char spec[768];
    snprintf(spec, sizeof(spec), "%s:./%s", cfg->since_rev, m->file);
    char *show_argv[] = { "git", "-C", (char *)abs_proj, "show", spec, NULL };
    size_t old_len = 0;
    int ec = 0;
    char *old_src = exec_capture_argv(show_argv, &old_len, &ec);
    if (old_src && ec == 0) {
      patch_rc = tmt_write_file_atomic(abs_target, old_src, old_len);
    }
    free(old_src);
  } else {
    size_t slen = 0;
    char *src = tmt_read_file(abs_target, &slen);
    if (src) {
      char *mut_src = NULL;
      size_t mut_len = 0;
      if (tmt_apply_single_source_mutant(src, slen, m, &mut_src, &mut_len) == 0) {
        patch_rc = tmt_write_file_atomic(abs_target, mut_src, mut_len);
        free(mut_src);
      }
      free(src);
    }
  }

  if (patch_rc != 0) {
    *out_verdict = TMT_V_NON_VIABLE;
    snprintf(out_evidence, 32, "source-replay");
    snprintf(out_detail, 256, "failed to apply source patch");
    return -1;
  }
  return 0;
}

bool tmt_source_replay_workdir_exclusion(const tmt_config *cfg, const char *abs_proj, const char *workdir,
                                         char *out, size_t cap) {
  clone_exclude_set excludes;
  if (build_clone_excludes(cfg, abs_proj, workdir, &excludes) != 0) return false;
  if (excludes.work_idx < 0) return false;
  snprintf(out, cap, "%s", excludes.items[excludes.work_idx]);
  return true;
}

bool tmt_source_replay_excluded(const tmt_config *cfg, const char *abs_proj, const char *workdir,
                                const char *rel_file) {
  clone_exclude_set excludes;
  return build_clone_excludes(cfg, abs_proj, workdir, &excludes) == 0 &&
         exclude_relation(&excludes, rel_file) == TMT_CLONE_SKIP;
}

/* The end of the failing command's output in the copy check (which runs alone, with m == NULL) */
static char g_check_tail[200];

static void output_tail(const tmt_proc_result *r, char tail[200]) {
  const char *t = r->stderr_tail;
  size_t n = strlen(t);
  while (n > 0 && (t[n - 1] == '\n' || t[n - 1] == ' ')) n--;
  size_t from = n > 199 ? n - 199 : 0;
  while (from < n && ((unsigned char)t[from] & 0xC0) == 0x80) from++; /* start on a whole character */
  snprintf(tail, 200, "%.*s", (int)(n - from), t + from);
}

static void keep_check_tail(const tmt_mutant *m, const tmt_proc_result *r) {
  if (!m) output_tail(r, g_check_tail);
}

int tmt_source_replay_check_copy(const tmt_config *cfg, const char *abs_proj, const char *workdir,
                                 double timeout_sec, const char *timeout_flag,
                                 const char *const *touch_files, size_t touch_count,
                                 bool sanitizer, double *test_sec, char *err, size_t err_cap) {
  uint32_t verdict = 0;
  char evidence[32] = "", detail[256] = "";
  g_touch_files = touch_files;
  g_touch_count = touch_count;
  g_check_sanitizer = sanitizer;
  g_check_tail[0] = '\0';
  int rc = tmt_source_replay_mutant(cfg, abs_proj, workdir, 0, timeout_sec, NULL, &verdict, evidence, detail, test_sec, NULL, NULL);
  g_touch_files = NULL;
  g_touch_count = 0;
  g_check_sanitizer = false;
  if (rc == 0 && verdict == TMT_V_SOURCE_SURVIVOR) return 0;
  if (verdict == TMT_V_TIMEOUT) {
    const char *flag = timeout_flag ? timeout_flag
                     : (sanitizer ? "--sanitizer-baseline-timeout" : "--timeout");
    snprintf(detail, sizeof(detail), "the tests ran past their time limit of %g s (raise it with %s <SEC>)",
             timeout_sec, flag);
  }
  const char *what = detail[0] ? detail
                     : verdict == TMT_V_NON_VIABLE ? "the build failed"
                                                   : "the tests failed";
  if (verdict == TMT_V_NON_VIABLE && strncmp(detail, "source mutant did not compile", 29) == 0) {
    what = "the build failed";
  }
  if (sanitizer) {
    snprintf(err, err_cap,
             "the unmutated project does not build and pass its tests with sanitizer_build_cmd (%s); fix "
             "what the sanitizer reports, or the sanitizer build, before survivors can be re-run in it", what);
  } else {
    snprintf(err, err_cap,
             "the unmutated project does not build and pass its tests in the build copy (%s); a path "
             "left out with clone_exclude is likely needed by the build or the tests", what);
  }
  size_t used = strlen(err);
  if (g_check_tail[0] && used + 1 < err_cap) snprintf(err + used, err_cap - used, ". Last output: %s", g_check_tail);
  return -1;
}

static int prepare_copy(const tmt_config *cfg, const char *abs_proj, const char *workdir,
                        const tmt_mutant *m, char iso_dir[1280], uint32_t *out_verdict,
                        char out_evidence[32], char out_detail[256]) {
  int in = snprintf(iso_dir, 1280, "%s/iso-XXXXXX", workdir);
  if (in <= 0 || (size_t)in >= 1280 || !mkdtemp(iso_dir)) {
    *out_verdict = TMT_V_ERROR;
    snprintf(out_evidence, 32, "source-replay");
    snprintf(out_detail, 256, "failed to create isolated temp dir");
    return -1;
  }

  clone_exclude_set excludes;
  if (build_clone_excludes(cfg, abs_proj, workdir, &excludes) != 0) {
    iso_rm_rf(iso_dir);
    *out_verdict = TMT_V_ERROR;
    snprintf(out_evidence, 32, "source-replay");
    snprintf(out_detail, 256, "the work directory lies in the project but cannot be left out of the build copy (use a shorter path outside it)");
    return -1;
  }
  if (m && exclude_relation(&excludes, m->file) == TMT_CLONE_SKIP) {
    iso_rm_rf(iso_dir);
    *out_verdict = TMT_V_ERROR;
    snprintf(out_evidence, 32, "source-replay");
    snprintf(out_detail, 256, "mutated source lies in a path left out of the build copy (clone_exclude)");
    return -1;
  }

  int proj_fd = open(abs_proj, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
  if (proj_fd < 0 || clone_dir_filtered(proj_fd, abs_proj, iso_dir, "", &excludes) != 0) {
    iso_rm_rf(iso_dir);
    *out_verdict = TMT_V_ERROR;
    snprintf(out_evidence, 32, "source-replay");
    snprintf(out_detail, 256, "failed to clone isolated workspace");
    return -1;
  }

  if (!m) touch_sources_in_copy(iso_dir);
  if (m && apply_mutant_in_copy(cfg, abs_proj, iso_dir, m, out_verdict, out_evidence, out_detail) != 0) {
    iso_rm_rf(iso_dir);
    return -1;
  }

  return 0;
}

tmt_proof_result tmt_proof_trial(const tmt_config *cfg, const char *abs_proj, const char *workdir,
                                 const tmt_mutant *m, bool control, char detail[256]) {
  char iso_dir[1280], evidence[32];
  uint32_t verdict = 0;
  if (prepare_copy(cfg, abs_proj, workdir, control ? NULL : m, iso_dir, &verdict, evidence, detail) != 0)
    return TMT_PROOF_UNKNOWN;
  if (control) {
    /* Make incremental proofs rebuild the same input as the mutant trial. */
    char path[PATH_MAX];
    wait_past_outputs_built_second();
    if (!join_path(path, sizeof(path), iso_dir, m->file) ||
        utimensat(AT_FDCWD, path, NULL, AT_SYMLINK_NOFOLLOW) != 0) {
      iso_rm_rf(iso_dir);
      snprintf(detail, 256, "cannot touch proof input");
      return TMT_PROOF_UNKNOWN;
    }
  }
  tmt_proc_result r = {0};
  const char *env[] = {NULL};
  tmt_setup_progress phase = tmt_setup_start(cfg, control ? "proof-baseline" : "proof", 1);
  int rc = tmt_runner_exec_setup(&phase, cfg->proof_cmd, iso_dir, env, cfg->build_timeout_sec,
                                 cfg->kill_grace_sec, cfg->network_none, &r);
  iso_rm_rf(iso_dir);
  if (rc || r.spawn_failed) {
    tmt_process_failure(detail, "proof", &r);
    return TMT_PROOF_UNKNOWN;
  }
  snprintf(detail, 256, "proof exit=%d signal=%d timed_out=%d", r.exit_code, r.term_sig, r.timed_out);
  if (r.timed_out || r.term_sig) return TMT_PROOF_UNKNOWN;
  if (r.exit_code == 0) return TMT_PROOF_PASS;
  return r.exit_code == cfg->proof_failure_exit ? TMT_PROOF_FAIL : TMT_PROOF_UNKNOWN;
}

int tmt_source_replay_mutant(const tmt_config *cfg, const char *abs_proj, const char *workdir,
                             size_t trial_idx, double timeout_sec, const tmt_mutant *m,
                             uint32_t *out_verdict, char out_evidence[32], char out_detail[256], double *test_sec, double *build_sec,
                             tmt_compile_list *list) {
  (void)trial_idx;
  char iso_dir[1280];
  if (prepare_copy(cfg, abs_proj, workdir, m, iso_dir, out_verdict, out_evidence, out_detail) != 0)
    return *out_verdict == TMT_V_NON_VIABLE ? 0 : -1;

  const char *real_cc = cfg->source_cc[0] ? cfg->source_cc : getenv("TMT_REAL_CC");
  const char *real_cxx = getenv("TMT_REAL_CXX");
  char source_cxx[1200] = "";
  if (cfg->source_cc[0]) {
    /* Pair tmt-source-cc with its sibling tmt-cxx so C++-only builds are also recorded and protected. */
    const char *slash = strrchr(cfg->source_cc, '/');
    if (slash && (size_t)(slash - cfg->source_cc) + 10 < sizeof(source_cxx)) {
      snprintf(source_cxx, sizeof(source_cxx), "%.*s/tmt-cxx", (int)(slash - cfg->source_cc), cfg->source_cc);
      real_cxx = source_cxx;
    }
  }
#ifdef __APPLE__
  if (!real_cc || !real_cc[0]) real_cc = "/usr/bin/clang";
  if (!real_cxx || !real_cxx[0]) real_cxx = "/usr/bin/clang++";
#else
  if (!real_cc || !real_cc[0]) real_cc = "cc";
  if (!real_cxx || !real_cxx[0]) real_cxx = "c++";
#endif
  char env_cc[1200], env_cxx[1240];
  snprintf(env_cc, sizeof(env_cc), "CC=%s", real_cc);
  snprintf(env_cxx, sizeof(env_cxx), "CXX=%s", real_cxx);
  char rec_path[1320] = "", real_iso[PATH_MAX] = "";
  char env_rec[1400] = "", env_orig_root[PATH_MAX + 32] = "", env_copy_root[PATH_MAX + 32] = "";
  if (!realpath(iso_dir, real_iso)) snprintf(real_iso, sizeof(real_iso), "%s", iso_dir);
  snprintf(env_orig_root, sizeof(env_orig_root), "TMT_REPLAY_ORIG_ROOT=%s", abs_proj);
  snprintf(env_copy_root, sizeof(env_copy_root), "TMT_REPLAY_COPY_ROOT=%s", real_iso);
  if (m) {
    snprintf(rec_path, sizeof(rec_path), "%s.rec", iso_dir);
    unlink(rec_path);
    snprintf(env_rec, sizeof(env_rec), "TMT_REPLAY_RECORD_FILE=%s", rec_path);
  }
  /* Messages in English, the rest of the locale as it was: whether a process of the build was
     stopped by a signal is read from what make and the compiler drivers print. LC_ALL would
     override LC_MESSAGES: it is emptied (an empty value counts as unset) and its value given to
     each of the other categories, so that none falls back to another inherited LC_* */
  static const char *const k_categories[] = { "LANG", "LC_CTYPE", "LC_COLLATE", "LC_NUMERIC", "LC_TIME",
                                              "LC_MONETARY", "LC_PAPER", "LC_NAME", "LC_ADDRESS",
                                              "LC_TELEPHONE", "LC_MEASUREMENT", "LC_IDENTIFICATION" };
  enum { NCAT = sizeof(k_categories) / sizeof(k_categories[0]) };
  char cat_env[NCAT][300];
  const char *benv[NCAT + 10];
  size_t nb = 0;
  benv[nb++] = env_cc;
  benv[nb++] = env_cxx;
  benv[nb++] = env_orig_root;
  benv[nb++] = env_copy_root;
  if (m) benv[nb++] = env_rec;
  benv[nb++] = "LC_MESSAGES=C";
  const char *lc_all = getenv("LC_ALL");
  if (lc_all && lc_all[0]) {
    benv[nb++] = "LC_ALL=";
    for (size_t c = 0; c < NCAT; c++) {
      snprintf(cat_env[c], sizeof(cat_env[c]), "%s=%s", k_categories[c], lc_all);
      benv[nb++] = cat_env[c];
    }
  }
  benv[nb] = NULL;

  tmt_proc_result bres;
  tmt_setup_progress phase;
  if (!m) phase = tmt_setup_start(cfg, g_check_sanitizer ? "sanitizer-build" : "copy-build", 1);
  if (tmt_runner_exec_build(m ? NULL : &phase, list, m ? m->file : NULL, cfg->build_cmd, iso_dir, benv, cfg->build_timeout_sec, cfg->kill_grace_sec, false, &bres) != 0 || bres.spawn_failed) {
    if (rec_path[0]) unlink(rec_path);
    iso_rm_rf(iso_dir);
    *out_verdict = TMT_V_ERROR;
    snprintf(out_evidence, 32, "source-replay");
    tmt_process_failure(out_detail, "isolated build", &bres);
    return -1;
  }
  if (build_sec) *build_sec = bres.elapsed_sec;

  /* Inspect replay compile records before classifying build exit codes or deleting iso_dir. */
  bool saw_orig_src = false;
  bool saw_copy_compile = false;
  bool saw_target_in_copy = false;
  size_t rec_entries = 0;
  if (m && rec_path[0]) {
    size_t rlen = 0;
    char *rbuf = tmt_read_file(rec_path, &rlen);
    unlink(rec_path);
    if (rbuf) {
      char expected_target[PATH_MAX] = "";
      char joined_target[PATH_MAX];
      if (join_path(joined_target, sizeof(joined_target), real_iso, m->file)) {
        if (!realpath(joined_target, expected_target)) {
          snprintf(expected_target, sizeof(expected_target), "%s", joined_target);
        }
      }
      size_t orig_len = strlen(abs_proj);
      size_t copy_len = strlen(real_iso);
      char *line = rbuf;
      while (line && *line) {
        char *nl = strchr(line, '\n');
        if (nl) *nl = '\0';
        char *tab = strchr(line, '\t');
        if (tab) *tab = '\0';
        if (line[0]) {
          rec_entries++;
          if (strcmp(line, "FOREIGN_OUT") == 0) {
            saw_orig_src = true;
          } else {
            bool in_copy = strncmp(line, real_iso, copy_len) == 0 &&
                           (line[copy_len] == '/' || line[copy_len] == '\0');
            bool in_orig = strncmp(line, abs_proj, orig_len) == 0 &&
                           (line[orig_len] == '/' || line[orig_len] == '\0');
            if (in_orig && !in_copy) saw_orig_src = true;
            if (in_copy) {
              saw_copy_compile = true;
              if (expected_target[0] && strcmp(line, expected_target) == 0) {
                saw_target_in_copy = true;
              }
            }
          }
        }
        line = nl ? nl + 1 : NULL;
      }
      free(rbuf);
    }
  }
  if (saw_orig_src) {
    iso_rm_rf(iso_dir);
    *out_verdict = TMT_V_ERROR;
    snprintf(out_evidence, 32, "source-replay");
    snprintf(out_detail, 256,
             "isolated build compiled original project source instead of mutated copy (absolute path in build files)");
    return 0;
  }
  if (m && bres.exit_code == 0 && !bres.timed_out && bres.term_sig == 0 && rec_entries > 0 && !saw_copy_compile) {
    iso_rm_rf(iso_dir);
    *out_verdict = TMT_V_ERROR;
    snprintf(out_evidence, 32, "source-replay");
    snprintf(out_detail, 256,
             "isolated build succeeded without compiling any source in the mutated copy");
    return 0;
  }
  if (m && bres.exit_code == 0 && !bres.timed_out && bres.term_sig == 0 && rec_entries > 0 && !saw_target_in_copy) {
    /* If the target is a standalone C/C++ translation unit that was compiled directly in the
       baseline (including merged incremental compile records), compiling only some other TU in
       the copy means the target's stale object was reused. */
    size_t flen = strlen(m->file);
    bool is_tu_src = (flen > 2 && strcmp(m->file + flen - 2, ".c") == 0) ||
                     (flen > 3 && strcmp(m->file + flen - 3, ".cc") == 0) ||
                     (flen > 4 && (strcmp(m->file + flen - 4, ".cpp") == 0 || strcmp(m->file + flen - 4, ".cxx") == 0));
    if (is_tu_src) {
      char orig_target[PATH_MAX], joined_orig[PATH_MAX];
      bool target_compiled_in_baseline = false;
      if (join_path(joined_orig, sizeof(joined_orig), abs_proj, m->file) && realpath(joined_orig, orig_target)) {
        char tus_path[1280];
        snprintf(tus_path, sizeof(tus_path), "%s/baseline-tus.txt", workdir);
        size_t tlen = 0;
        char *tbuf = tmt_read_file(tus_path, &tlen);
        if (tbuf) {
          for (char *p = tbuf; p && *p;) {
            char *nl = strchr(p, '\n');
            if (nl) *nl = '\0';
            if (strcmp(p, orig_target) == 0) { target_compiled_in_baseline = true; break; }
            p = nl ? nl + 1 : NULL;
          }
          free(tbuf);
        }
      }
      if (target_compiled_in_baseline) {
        iso_rm_rf(iso_dir);
        *out_verdict = TMT_V_ERROR;
        snprintf(out_evidence, 32, "source-replay");
        snprintf(out_detail, 256,
                 "isolated build compiled other files but did not recompile mutated target '%s'", m->file);
        return 0;
      }
    }
  }
  if (m && bres.exit_code == 0 && !bres.timed_out && bres.term_sig == 0 && rec_entries == 0 && cfg->source_cc[0]) {
    /* If the baseline build (or merged incremental compile records) recorded compiler invocations
       via our wrapper, an isolated rebuild that compiles nothing at all (e.g. Make saw an
       absolute-path target as up-to-date) cannot have tested the mutated copy. */
    char tus_path[1280];
    snprintf(tus_path, sizeof(tus_path), "%s/baseline-tus.txt", workdir);
    struct stat tst;
    bool baseline_used_wrapper = (stat(tus_path, &tst) == 0 && tst.st_size > 0);
    if (baseline_used_wrapper) {
      iso_rm_rf(iso_dir);
      *out_verdict = TMT_V_ERROR;
      snprintf(out_evidence, 32, "source-replay");
      snprintf(out_detail, 256,
               "isolated build succeeded without recompiling the mutated copy (check for absolute paths in build files)");
      return 0;
    }
  }
  if (bres.exit_code != 0 || bres.timed_out) keep_check_tail(m, &bres);
  if (bres.timed_out) {
    /* Out of time is not a compiler that rejected the mutant: no verdict, and the run is incomplete
       (a cold rebuild or a loaded machine runs past the limit) */
    iso_rm_rf(iso_dir);
    *out_verdict = TMT_V_ERROR;
    snprintf(out_evidence, 32, "source-replay");
    snprintf(out_detail, 256, "the build ran past its time limit of %g s (raise it with --build-timeout <SEC> or "
                              "build_timeout in tmt.toml)", cfg->build_timeout_sec);
    return 0;
  }
  if (bres.term_sig != 0) {
    /* A build killed by a signal (out of memory, a stop from outside) is not a compiler that
       rejected the mutant */
    iso_rm_rf(iso_dir);
    *out_verdict = TMT_V_ERROR;
    snprintf(out_evidence, 32, "source-replay");
    snprintf(out_detail, 256, "the isolated build was killed by signal %d", bres.term_sig);
    return 0;
  }
  if (bres.term_sig == 0 && (bres.exit_code == 126 || bres.exit_code == 127)) {
    iso_rm_rf(iso_dir);
    *out_verdict = TMT_V_ERROR;
    snprintf(out_evidence, 32, "source-replay");
    snprintf(out_detail, 256, "isolated build command failed to execute (exit=%d)", bres.exit_code);
    return -1;
  }
  /* A shell step killed by a signal (stopped from outside, or a crashed compiler) leaves its status:
     dash prints nothing for it */
  bool stop_status = bres.exit_code == 128 + SIGHUP || bres.exit_code == 128 + SIGINT ||
                     bres.exit_code == 128 + SIGKILL || bres.exit_code == 128 + SIGTERM ||
                     bres.exit_code == 128 + SIGSEGV || bres.exit_code == 128 + SIGABRT;
  if (bres.exit_code != 0 && (bres.saw_signal_msg || stop_status)) {
    /* A compiler killed under make (out of memory, a stop from outside): make exits 2 and only its
       message tells; that is no compiler that rejected the mutant */
    iso_rm_rf(iso_dir);
    *out_verdict = TMT_V_ERROR;
    snprintf(out_evidence, 32, "source-replay");
    snprintf(out_detail, 256, "a process of the isolated build was stopped by a signal (exit=%d)", bres.exit_code);
    return 0;
  }
  if (bres.exit_code != 0) {
    iso_rm_rf(iso_dir);
    /* Resource failures do not show that the compiler rejected this mutation. */
    if (bres.resource_error) {
      *out_verdict = TMT_V_ERROR;
      snprintf(out_evidence, 32, "source-replay");
      snprintf(out_detail, 256, "isolated build resource failure (exit=%d): %s", bres.exit_code, bres.resource_error);
      return 0;
    }
    *out_verdict = TMT_V_NON_VIABLE;
    snprintf(out_evidence, 32, "source-replay");
    /* with the build's first line that says "error:" (the compiler's diagnostic, not the "1 error
       generated." after it), or else its last line that says error */
    const char *t = bres.stderr_tail, *err_line = NULL, *any_line = NULL;
    for (const char *p = t; p && *p && !err_line;) {
      const char *nl = strchr(p, '\n');
      size_t n = nl ? (size_t)(nl - p) : strlen(p);
      for (size_t k = 0; k + 5 <= n; k++) {
        if (memcmp(p + k, "error", 5) == 0) {
          if (k + 6 <= n && p[k + 5] == ':') err_line = p;
          else any_line = p;
          break;
        }
      }
      p = nl ? nl + 1 : NULL;
    }
    if (!err_line) err_line = any_line;
    char line[200] = "";
    if (err_line) {
      char raw[200];
      size_t n = strcspn(err_line, "\n");
      if (n >= sizeof(raw)) n = sizeof(raw) - 1;
      memcpy(raw, err_line, n);
      raw[n] = '\0';
      tmt_sanitize_terminal(raw, line, sizeof(line));
    }
    if (!line[0]) output_tail(&bres, line);
    snprintf(out_detail, 256, "source mutant did not compile (exit=%d)%s%s",
             bres.exit_code, line[0] ? ": " : "", line);
    return 0;
  }

  tmt_proc_result tres;
  if (!m) phase = tmt_setup_start(cfg, g_check_sanitizer ? "sanitizer-test" : "copy-test", 1);
  int test_rc = m ? tmt_runner_exec(m, cfg->test_cmd, iso_dir, NULL, timeout_sec, cfg->kill_grace_sec, cfg->network_none, &tres)
                  : tmt_runner_exec_setup(&phase, cfg->test_cmd, iso_dir, NULL, timeout_sec, cfg->kill_grace_sec, cfg->network_none, &tres);
  if (test_rc != 0 || tres.spawn_failed) {
    iso_rm_rf(iso_dir);
    *out_verdict = TMT_V_ERROR;
    snprintf(out_evidence, 32, "source-replay");
    tmt_process_failure(out_detail, "isolated test", &tres);
    return -1;
  }
  iso_rm_rf(iso_dir);
  if (test_sec) *test_sec = tres.elapsed_sec;
  if (tres.exit_code != 0 || tres.term_sig != 0 || tres.timed_out) keep_check_tail(m, &tres);

  if (tres.timed_out) {
    snprintf(out_detail, 256, "the isolated tests ran past their time limit of %g s (raise it with --timeout <SEC>)", timeout_sec);
    if (cfg->timeout_as_killed && m) {
      *out_verdict = TMT_V_KILLED;
      snprintf(out_evidence, 32, "timeout-killed");
    } else {
      *out_verdict = TMT_V_TIMEOUT;
      snprintf(out_evidence, 32, "source-replay");
    }
  } else if (tres.term_sig == 0 && (tres.exit_code == 126 || tres.exit_code == 127)) {
    *out_verdict = TMT_V_ERROR;
    snprintf(out_evidence, 32, "source-replay");
    snprintf(out_detail, 256, "isolated test command failed to execute (exit=%d)", tres.exit_code);
  } else if (tres.exit_code != 0 || tres.term_sig != 0) {
    int cls = tmt_classify_test_exit(cfg, tres.exit_code, tres.term_sig);
    if (cls == TMT_TEST_EXIT_ERROR) {
      *out_verdict = TMT_V_ERROR;
      snprintf(out_evidence, 32, "source-replay");
      if (tres.term_sig != 0) {
        snprintf(out_detail, 256, "test stopped by signal=%d (not in --test-killed-exit)", tres.term_sig);
      } else if (cfg->has_test_killed_exit) {
        snprintf(out_detail, 256, "test exit=%d is not in --test-killed-exit", tres.exit_code);
      } else {
        snprintf(out_detail, 256, "test exit=%d matched --test-error-exit", tres.exit_code);
      }
      if (cfg->trial_stderr && !cfg->sanitizer_replay) {
        tmt_append_trial_stderr(out_detail, &tres);
      }
    } else {
      *out_verdict = TMT_V_KILLED;
      snprintf(out_evidence, 32, tres.term_sig != 0 ? "replayed-crash" : "source-replay");
      if (cfg->trial_stderr && !cfg->sanitizer_replay) {
        snprintf(out_detail, 256, "test exit=%d signal=%d", tres.exit_code, tres.term_sig);
        tmt_append_trial_stderr(out_detail, &tres);
      } else if (cfg->sanitizer_replay) {
        char tail[200];
        output_tail(&tres, tail);
        snprintf(out_detail, 256, "test %s=%d%s%s", tres.term_sig ? "signal" : "exit",
                 tres.term_sig ? tres.term_sig : tres.exit_code, tail[0] ? ": " : "", tail);
      }
    }
  } else {
    *out_verdict = (m && m->rule == TMT_RULE_PR_REVERT) ? TMT_V_UNTESTED_CHANGE : TMT_V_SOURCE_SURVIVOR;
    snprintf(out_evidence, 32, "source-replay");
  }
  return 0;
}
