#define _POSIX_C_SOURCE 200809L
#define _XOPEN_SOURCE 700
#ifdef __APPLE__
#define _DARWIN_C_SOURCE
#endif

#include "tmt_internal.h"
#include "tmt_gate_policy.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#ifdef __APPLE__
#include <sys/clonefile.h>
#endif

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
#define CLONE_EXCLUDE_TOTAL (DEFAULT_CLONE_EXCLUDE_COUNT + 1 + TMT_CLONE_EXCLUDE_MAX + TMT_OUTPUT_MAX)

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
  for (int i = 0; cfg && i < cfg->clone_exclude_count; i++) {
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
  int rc = 0;
  for (;;) {
    errno = 0;
    struct dirent *de = readdir(d);
    if (!de) { if (errno) rc = -1; break; }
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
  return closedir(d) ? -1 : rc;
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

char *tmt_git_file_at(const char *abs_proj, const char *rev, const char *rel_file, size_t *out_len) {
  char spec[768];
  snprintf(spec, sizeof(spec), "%s:./%s", rev, rel_file);
  char *show_argv[] = { "git", "-C", (char *)abs_proj, "show", spec, NULL };
  int ec = 0;
  char *text = exec_capture_argv(show_argv, out_len, &ec);
  if (ec == 0) return text;
  free(text);
  return NULL;
}

bool tmt_git_file_absent(const char *abs_proj, const char *rev, const char *rel_file) {
  char path[768];
  const int n = snprintf(path, sizeof(path), "./%s", rel_file);
  if (n < 0 || (size_t)n >= sizeof(path)) return false;
  /* `git show` and `git cat-file -e` end alike for a file that is not there and for a failure */
  char *tree_argv[] = { "git", "-C", (char *)abs_proj, "ls-tree", "-z", "--name-only", (char *)rev, "--", path, NULL };
  int ec = 0;
  size_t len = 0;
  char *names = exec_capture_argv(tree_argv, &len, &ec);
  const bool absent = names && ec == 0 && len == 0;
  free(names);
  return absent;
}

int tmt_git_apply_since(tmt_config *cfg, const char *abs_proj,
                        tmt_mutant_list *undo_mutants, tmt_scan_summary *scan, char *err, size_t err_cap) {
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
                        "--no-ext-diff", "--src-prefix=a/", "--dst-prefix=b/", cfg->since_rev, "--", "*.c", "*.h", "*.inc", "*.inl", "*.hh", "*.hpp", "*.hxx", NULL };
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
      tmt_selection_note(scan, abs_proj, new_file, "outside include patterns");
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
  char *untracked_argv[] = { "git", "-C", (char *)abs_proj, "-c", "core.quotepath=false", "ls-files", "-z", "--others", "--exclude-standard", "--", "*.c", "*.h", "*.inc", "*.inl", "*.hh", "*.hpp", "*.hxx", NULL };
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
      if (ul[0] && !since_file_selected(cfg, abs_proj, ul, had_explicit_includes)) {
        tmt_selection_note(scan, abs_proj, ul, "outside include patterns");
      } else if (ul[0]) {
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
static _Thread_local tmt_output_capture *check_capture;
/* A source of the copy to break with #error, to learn whether the build or the tests read it */
static const char *g_break_file;

/* Where the build of a copy takes a target source from, as the check of the copy found */
typedef enum {
  SOURCE_USE_UNKNOWN = 0, /* not checked: the record of each replayed build decides */
  SOURCE_USE_COPY,        /* from the copy: a mutant there is built */
  SOURCE_USE_ORIGINAL,    /* from the project itself (an absolute path): a mutant in the copy is not */
  SOURCE_USE_HIDDEN,      /* not from the copy, and the build names the project by its full path */
  SOURCE_USE_NONE         /* neither the build nor the tests of the copy read it: dead code */
} source_use;

typedef struct {
  char file[512];
  source_use use;
} checked_source;

static checked_source *g_checked; /* written before the workers start, read by them */
static size_t g_checked_count;

static source_use source_use_of(const char *file) {
  for (size_t i = 0; i < g_checked_count; i++) {
    if (strcmp(g_checked[i].file, file) == 0) return g_checked[i].use;
  }
  return SOURCE_USE_UNKNOWN;
}

static void touch_sources_in_copy(const char *iso_dir) {
  if (g_touch_count == 0) return;
  wait_past_outputs_built_second();
  for (size_t i = 0; i < g_touch_count; i++) {
    char path[PATH_MAX];
    if (!join_path(path, sizeof(path), iso_dir, g_touch_files[i])) continue;
    (void)utimensat(AT_FDCWD, path, NULL, AT_SYMLINK_NOFOLLOW);
  }
}

/* What a source that calls this ("": it cannot be checked) is refused with */
static void signal_refusal(const char *call, char out_detail[256]) {
  if (call[0]) {
    snprintf(out_detail, 256, "signal code: the source to rebuild calls %s(), and did not when the run began "
                              "(--allow-signal-code)", call);
  } else {
    snprintf(out_detail, 256, "signal code: the source to rebuild cannot be checked (--allow-signal-code)");
  }
}

/* Whether the source a mutant is made of may run: the copy may hold another text than the one the run
   checked before its baseline (a test or a build wrote it since, Git shows another one) */
static bool source_may_run(const tmt_config *cfg, const char *text, size_t len, char out_detail[256]) {
  const char *call = cfg->allow_signal_code ? NULL : tmt_text_signal_call(text, len);
  if (call) signal_refusal(call, out_detail);
  return !call;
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
  bool refused = false;
  if (m->rule == TMT_RULE_PR_REVERT) {
    size_t old_len = 0;
    char *old_src = tmt_git_file_at(abs_proj, cfg->since_rev, m->file, &old_len);
    if (old_src) {
      refused = !source_may_run(cfg, old_src, old_len, out_detail);
      if (!refused) patch_rc = tmt_write_file_atomic(abs_target, old_src, old_len);
    }
    free(old_src);
  } else {
    size_t slen = 0;
    char *src = tmt_read_file(abs_target, &slen);
    if (src) {
      char *mut_src = NULL;
      size_t mut_len = 0;
      refused = !source_may_run(cfg, src, slen, out_detail);
      if (!refused && tmt_apply_single_source_mutant(src, slen, m, &mut_src, &mut_len) == 0) {
        patch_rc = tmt_write_file_atomic(abs_target, mut_src, mut_len);
        free(mut_src);
      }
      free(src);
    }
  }

  if (refused) {
    *out_verdict = TMT_V_ERROR;
    snprintf(out_evidence, 32, "source-replay");
    return -1;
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
static char g_check_tail[896];

static void output_tail(const tmt_proc_result *r, char tail[200]) {
  const char *t = r->stderr_tail;
  size_t n = strlen(t);
  while (n > 0 && (t[n - 1] == '\n' || t[n - 1] == ' ')) n--;
  size_t from = n > 199 ? n - 199 : 0;
  while (from < n && ((unsigned char)t[from] & 0xC0) == 0x80) from++; /* start on a whole character */
  snprintf(tail, 200, "%.*s", (int)(n - from), t + from);
}

static void keep_check_tail(const tmt_mutant *m, const tmt_proc_result *r) {
  if (!m && r->failure_log[0]) snprintf(g_check_tail, sizeof(g_check_tail), "%s", r->failure_log);
  else if (!m) output_tail(r, g_check_tail);
}

/* ---- The state copies are made of ---- */

/* Defined here, declared by campaign.c itself */
bool tmt_file_holds_instrumented_code(const char *path);
const char *tmt_source_replay_take_snapshot(const tmt_config *cfg, const char *abs_proj, const char *workdir);
void tmt_source_replay_drop_snapshot(void);

/* An object, archive or linked program (ELF, Mach-O, ar, LLVM bitcode) */
static bool binary_magic(const unsigned char *b, size_t n) {
  static const unsigned char k_magic[][4] = {
    { 0x7f, 'E', 'L', 'F' }, { 0xcf, 0xfa, 0xed, 0xfe }, { 0xce, 0xfa, 0xed, 0xfe }, { 0xca, 0xfe, 0xba, 0xbe },
    { 0xca, 0xfe, 0xba, 0xbf }, { '!', '<', 'a', 'r' }, { 'B', 'C', 0xc0, 0xde }, { 0xde, 0xc0, 0x17, 0x0b },
  };
  for (size_t i = 0; n >= 4 && i < sizeof(k_magic) / sizeof(k_magic[0]); i++) {
    if (memcmp(b, k_magic[i], 4) == 0) return true;
  }
  return false;
}

/* Whether a binary holds the marker of an instrumented translation unit (see instrument.c). The marker
   is put together here: tmtc's own binary must not hold it */
bool tmt_file_holds_instrumented_code(const char *path) {
  static const char part1[] = "tmt-c-", part2[] = "instrumented-tu:";
  char mark[40];
  volatile size_t l1 = sizeof(part1) - 1, l2 = sizeof(part2) - 1;
  memcpy(mark, part1, l1);
  memcpy(mark + l1, part2, l2);
  size_t ml = l1 + l2;
  int fd = open(path, O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
  struct stat st;
  if (fd < 0) return false;
  bool found = false;
  if (fstat(fd, &st) == 0 && S_ISREG(st.st_mode) && st.st_size >= (off_t)ml) {
    size_t len = (size_t)st.st_size;
    unsigned char head[4];
    void *map = pread(fd, head, sizeof(head), 0) == (ssize_t)sizeof(head) && binary_magic(head, sizeof(head))
                    ? mmap(NULL, len, PROT_READ, MAP_PRIVATE, fd, 0) : MAP_FAILED;
    if (map != MAP_FAILED) {
      const char *p = map, *end = p + len - ml + 1;
      while (!found && p < end && (p = memchr(p, 't', (size_t)(end - p))) != NULL) found = memcmp(p++, mark, ml) == 0;
      (void)munmap(map, len);
    }
  }
  close(fd);
  return found;
}

/* The path in one line of the log of outputs when it is of this kind ('O' an instrumented output, 'K' an
   archive that also holds objects of others) and in the project: relative to it, else NULL */
static const char *logged_output(char *line, char kind, const char *abs_proj) {
  size_t len = strlen(line), plen = strlen(abs_proj);
  char got = 0;
  int at = 0;
  if (len < 2 || strcmp(line + len - 2, "\t.") != 0 ||
      sscanf(line, "%*u\t%*u\t%*d\t%*d\t%*d\t%c\t%*u\t%*u\t%n", &got, &at) != 1 || got != kind || at <= 0) return NULL;
  if (strncmp(line + at, abs_proj, plen) != 0 || line[at + plen] != '/') return NULL;
  line[len - 2] = '\0';
  return line + at + plen + 1;
}

/* Calls act for each path the log holds with this kind */
static void each_logged_output(const tmt_config *cfg, const char *abs_proj, char kind,
                               void (*act)(const char *rel, void *data), void *data) {
  size_t len = 0;
  char *log = cfg->outputs_log[0] ? tmt_read_file(cfg->outputs_log, &len) : NULL;
  for (char *line = log, *nl; line && (nl = strchr(line, '\n')) != NULL; line = nl + 1) {
    *nl = '\0';
    const char *rel = logged_output(line, kind, abs_proj);
    if (rel) act(rel, data);
  }
  free(log);
}

static void unlink_in_copy(const char *rel, void *data) {
  char path[PATH_MAX];
  if (join_path(path, sizeof(path), (const char *)data, rel)) (void)unlink(path);
}

typedef struct {
  const char *rel;
  bool found;
} path_query;

static void match_path(const char *rel, void *data) {
  path_query *q = (path_query *)data;
  q->found |= strcmp(q->rel, rel) == 0;
}

/* Removes every binary with instrumented code below dir: also those the build renamed or copied after
   compiling, which the log does not name. An archive logged as holding others' objects stays */
static void drop_marked_binaries(const tmt_config *cfg, const char *abs_proj, const char *dir, const char *rel_dir) {
  DIR *d = opendir(dir);
  if (!d) return;
  struct dirent *de;
  while ((de = readdir(d)) != NULL && !tmt_runner_interrupted(NULL)) {
    if (strcmp(de->d_name, ".") == 0 || strcmp(de->d_name, "..") == 0) continue;
    char path[PATH_MAX], rel[PATH_MAX];
    struct stat st;
    if (!join_path(path, sizeof(path), dir, de->d_name) || !join_path(rel, sizeof(rel), rel_dir, de->d_name) ||
        lstat(path, &st) != 0) continue;
    if (S_ISDIR(st.st_mode)) {
      drop_marked_binaries(cfg, abs_proj, path, rel);
    } else if (S_ISREG(st.st_mode) && tmt_file_holds_instrumented_code(path)) {
      path_query q = { .rel = rel };
      each_logged_output(cfg, abs_proj, 'K', match_path, &q);
      if (!q.found) (void)unlink(path);
    }
  }
  closedir(d);
}

/* The project as the baseline left it, without what the instrumented build wrote (empty: none taken).
   Every copy is made of it: what the tests of a mutant leave in the project reaches no other mutant,
   and an incremental build links no instrumented object into the plain program. */
static char g_snapshot_root[1280];
static char g_snapshot[1280];

/* The suffix starts just after the separator above the deepest requested parent. */
static bool make_copy_dir(const tmt_config *cfg, const char *workdir, const char *kind, const char *abs_proj,
                          char root[1280], char dir[1280], char detail[256]) {
  uint32_t max_up = 0;
  for (int i = 0; i < cfg->clone_include_count; i++) {
    uint32_t up = 0;
    for (const char *p = cfg->clone_includes[i]; !strncmp(p, "../", 3); p += 3) up++;
    if (up > max_up) max_up = up;
  }
  const char *name = abs_proj + strlen(abs_proj);
  for (uint32_t left = tmt_clone_include_layout_depth(max_up); left; left--) {
    if (name > abs_proj && name[-1] == '/') name--;
    if (name == abs_proj) {
      if (!max_up) { name = "project"; break; }
      snprintf(detail, 256, "clone_include depth exceeds project path depth");
      return false;
    }
    while (name > abs_proj && name[-1] != '/') name--;
  }
  snprintf(detail, 256, "failed to create isolated temp dir");
  int n = snprintf(root, 1280, "%s/%s-XXXXXX", workdir, kind);
  if (n <= 0 || n >= 1280 || !mkdtemp(root)) return false;
  if (join_path(dir, 1280, root, name)) {
    for (char *p = dir + strlen(root) + 1; ; p++) {
      if (*p && *p != '/') continue;
      char end = *p;
      *p = 0;
      if (mkdir(dir, 0700)) break;
      if (!end) { detail[0] = 0; return true; }
      *p = end;
    }
  }
  (void)tmt_runner_rm_rf_safe(root);
  return false;
}

static int clone_project(const char *src, const char *dst, const clone_exclude_set *excludes) {
  int fd = open(src, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
  return fd < 0 ? -1 : clone_dir_filtered(fd, src, dst, "", excludes);
}

static bool path_at_or_below(const char *path, const char *base, bool fold_case) {
  size_t n = strlen(base);
  int cmp = fold_case ? strncasecmp(path, base, n) : strncmp(path, base, n);
  return !cmp && (!path[n] || path[n] == '/' || n == 1);
}

/* Walk the normalized tail relative to the trusted ancestor. Keep the final descriptor for copying. */
static int open_include(char *path, size_t ancestor, struct stat *fst, const char **why) {
  *why = "cannot be inspected";
  char *part = path + ancestor + 1;
  path[ancestor] = 0;
  int fd = open(ancestor ? path : "/", O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
  path[ancestor] = '/';
  if (fd < 0) return -1;
  for (;;) {
    char *slash = strchr(part, '/');
    if (slash) *slash = 0;
    struct stat st;
    int next = -1;
    if (fstatat(fd, part, &st, AT_SYMLINK_NOFOLLOW)) {
      if (errno == ENOENT) *why = "does not exist";
    } else if (S_ISLNK(st.st_mode)) {
      *why = "contains a symlink";
    } else if (!S_ISDIR(st.st_mode) && (slash || !S_ISREG(st.st_mode))) {
      *why = slash ? "has a non-directory component" : "is not a regular file or directory";
    } else {
      next = openat(fd, part, O_RDONLY | O_NOFOLLOW | O_CLOEXEC | (slash ? O_DIRECTORY : O_NONBLOCK));
      if (next >= 0 && (fstat(next, fst) || fst->st_dev != st.st_dev || fst->st_ino != st.st_ino ||
                        !(S_ISDIR(st.st_mode) ? S_ISDIR(fst->st_mode) : S_ISREG(fst->st_mode)))) {
        close(next);
        next = -1;
        *why = "changed while opening";
      }
    }
    close(fd);
    if (slash) *slash = '/';
    if (next < 0 || !slash) return next;
    fd = next;
    part = slash + 1;
  }
}

static int copy_include_file(int fd, const char *dst, const struct stat *st) {
  int out = open(dst, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, st->st_mode & 0777);
  if (out < 0) return -1;
  char buf[8192];
  int rc = -1;
  while (!tmt_runner_interrupted(NULL)) {
    ssize_t n = read(fd, buf, sizeof(buf));
    if (n < 0 && errno == EINTR) continue;
    if (n <= 0) { rc = n == 0 ? 0 : -1; break; }
    for (ssize_t off = 0; off < n;) {
      ssize_t written = write(out, buf + off, (size_t)(n - off));
      if (written < 0 && errno == EINTR) continue;
      if (written <= 0) goto done;
      off += written;
    }
  }
  if (!rc) {
#ifdef __APPLE__
    struct timespec times[2] = {st->st_atimespec, st->st_mtimespec};
#else
    struct timespec times[2] = {st->st_atim, st->st_mtim};
#endif
    if (fchmod(out, st->st_mode & 07777) || futimens(out, times)) rc = -1;
  }
done:
  return close(out) ? -1 : rc;
}

typedef struct {
  const tmt_config *cfg;
  const char *base;
  const char *project;
  const clone_exclude_set *project_excludes;
  const char *root;
  const clone_exclude_set *excludes;
  tmt_strbuf *entries;
  char *failed;
  double started, last_notice;
} include_scan;

/* Consume fd. Never follow directory links recursively: only accept targets
   already covered by the ordinary walk. This also handles links back to a parent. */
static int fingerprint_include(int fd, const struct stat *expected, include_scan *scan,
                               const char *abs, const char *rel, unsigned depth) {
  const char *root = scan->root;
  tmt_strbuf *entries = scan->entries;
  struct stat st;
  if (depth > 64 || fstat(fd, &st) || st.st_dev != expected->st_dev || st.st_ino != expected->st_ino ||
      (st.st_mode & S_IFMT) != (expected->st_mode & S_IFMT) || tmt_runner_interrupted(NULL)) {
    close(fd);
    return -1;
  }
  unsigned mode = st.st_mode & 07777;
  if (S_ISREG(st.st_mode)) {
    char hex[65];
    double now = tmt_now_sec();
    bool large = st.st_size >= 64 * 1024 * 1024;
    if (!scan->cfg->quiet && (large || now - scan->last_notice >= 5)) {
      char clean[1024];
      tmt_sanitize_terminal(abs, clean, sizeof(clean));
      fprintf(stderr, "[tmtc] hashing --clone-include: %s (%lld bytes, %.1fs elapsed)\n",
              clean, (long long)st.st_size, now - scan->started);
      scan->last_notice = now;
    }
    int rc = tmt_sha256_fd_hex(fd, hex, tmt_runner_interrupted);
    if (!rc && lseek(fd, 0, SEEK_CUR) != st.st_size) rc = -1;
    if (close(fd) || rc) return -1;
    if (large && !scan->cfg->quiet)
      fprintf(stderr, "[tmtc] hashed %lld bytes in %.1fs\n", (long long)st.st_size, tmt_now_sec() - now);
    return sb_appendf(entries, "F%zu:%s%s:%o:%s%c", strlen(root), root, rel, mode, hex, 0);
  }
  DIR *dir = S_ISDIR(st.st_mode) ? fdopendir(fd) : NULL;
  if (!dir) { close(fd); return -1; }
  int rc = sb_appendf(entries, "D%zu:%s%s:%o%c", strlen(root), root, rel, mode, 0);
  while (!rc) {
    errno = 0;
    struct dirent *de = readdir(dir);
    if (!de) { if (errno) rc = -1; break; }
    const char *name = de->d_name;
    if (!strcmp(name, ".") || !strcmp(name, "..")) continue;
    char path[PATH_MAX], full[PATH_MAX];
    if (!join_path(path, sizeof(path), rel, name)) { rc = -1; break; }
    if (exclude_relation(scan->excludes, path) == TMT_CLONE_SKIP) continue;
    if (!join_path(full, sizeof(full), abs, name)) { rc = -1; break; }
    snprintf(scan->failed, PATH_MAX, "%s", full);
    struct stat child;
    if (fstatat(dirfd(dir), name, &child, AT_SYMLINK_NOFOLLOW)) { rc = -1; break; }
    bool link = S_ISLNK(child.st_mode);
    if (link) {
      char target[PATH_MAX];
      ssize_t len = readlinkat(dirfd(dir), name, target, sizeof(target));
      if (len < 0 || (size_t)len >= sizeof(target)) { rc = -1; break; }
      target[len] = 0;
      rc = sb_appendf(entries, "L%zu:%s%zu:%s%s%c", strlen(root), root, strlen(path), path, target, 0);
      if (rc) break;
      if (fstatat(dirfd(dir), name, &child, 0)) {
        if (errno == ENOENT || errno == ENOTDIR || errno == ELOOP) continue;
        rc = -1;
        break;
      }
      char resolved[PATH_MAX];
      if (!realpath(full, resolved)) { rc = -1; break; }
      if (S_ISREG(child.st_mode)) {
        /* The project walk knows which binaries are rebuilt on each invocation.
           An excluded target still needs its own content digest. */
        if (path_matches_output_cfg(scan->cfg, resolved)) continue;
        if (path_at_or_below(resolved, scan->project, scan->project_excludes->fold_case)) {
          const char *tail = resolved + strlen(scan->project);
          if (*tail && !strstr(tail, ".dSYM") && exclude_relation(scan->project_excludes, tail + 1) != TMT_CLONE_SKIP)
            continue;
        }
      } else if (S_ISDIR(child.st_mode)) {
        if (path_matches_output_cfg(scan->cfg, resolved)) { rc = -1; break; }
        const char *base = scan->base;
        const clone_exclude_set *set = scan->excludes;
        if (!path_at_or_below(resolved, base, set->fold_case)) {
          base = scan->project;
          set = scan->project_excludes;
          if (!path_at_or_below(resolved, base, set->fold_case) || strstr(resolved + strlen(base), ".dSYM")) {
            rc = -1;
            break;
          }
        }
        const char *tail = resolved + strlen(base);
        if (*tail && exclude_relation(set, tail + 1) == TMT_CLONE_SKIP) { rc = -1; break; }
        continue;
      }
    }
    if (!S_ISREG(child.st_mode) && !S_ISDIR(child.st_mode)) { rc = -1; break; }
    int sub = openat(dirfd(dir), name, O_RDONLY | O_CLOEXEC | O_NONBLOCK | (link ? 0 : O_NOFOLLOW));
    if (sub < 0) { rc = -1; break; }
    rc = fingerprint_include(sub, &child, scan, full, path, depth + 1);
  }
  return closedir(dir) ? -1 : rc;
}

/* A NULL root validates the original tree before the baseline without creating a copy. */
static int clone_includes(const tmt_config *cfg, const char *src_project, const char *workdir,
                          const char *root, const char *dir, bool snapshot_source, tmt_strbuf *entries, char detail[256]) {
  int count = cfg->clone_include_count;
  if (!count) return 0;
  char (*src)[PATH_MAX] = calloc(count, sizeof(*src));
  char (*dst)[PATH_MAX] = calloc(count, sizeof(*dst));
  clone_exclude_set *sets = calloc(count, sizeof(*sets));
  clone_exclude_set project_excludes;
  int fds[TMT_CLONE_INCLUDE_MAX], order[TMT_CLONE_INCLUDE_MAX];
  struct stat fst[TMT_CLONE_INCLUDE_MAX];
  for (int k = 0; k < count; k++) fds[k] = -1;
  char work[PATH_MAX];
  bool src_fold_case = false, dst_fold_case = false;
#ifdef _PC_CASE_SENSITIVE
  src_fold_case = pathconf(src_project, _PC_CASE_SENSITIVE) == 0;
  dst_fold_case = pathconf(root ? root : workdir, _PC_CASE_SENSITIVE) == 0;
#endif
  int i = 0;
  char failed[PATH_MAX] = "";
  const char *why = "out of memory";
  if (!src || !dst || !sets) goto fail;
  if (entries && build_clone_excludes(cfg, src_project, workdir, &project_excludes)) {
    why = "cannot resolve project exclusions";
    goto fail;
  }
  if (!snapshot_source && !realpath(workdir, work)) { why = "cannot resolve work directory"; goto fail; }
  for (i = 0; i < count; i++) {
    const char *tail = cfg->clone_includes[i];
    size_t a = strlen(src_project), b = strlen(dir);
    while (!strncmp(tail, "../", 3)) {
      while (a && src_project[a-1] != '/') a--;
      while (b && dir[b-1] != '/') b--;
      if (!a || !b || (root && b <= strlen(root)) || (a == 1 && !src_project[1])) {
        why = "depth exceeds project path depth";
        goto fail;
      }
      a--;
      b--;
      tail += 3;
    }
    if ((size_t)snprintf(src[i], PATH_MAX, "%.*s/%s", (int)a, src_project, tail) >= PATH_MAX ||
        (size_t)snprintf(dst[i], PATH_MAX, "%.*s/%s", (int)b, dir, tail) >= PATH_MAX) {
      why = "path too long";
      goto fail;
    }
    fds[i] = open_include(src[i], a, &fst[i], &why);
    if (fds[i] < 0) goto fail;
    char real[PATH_MAX];
    if (!realpath(src[i], real)) { why = "cannot be resolved"; goto fail; }
    if (path_at_or_below(dir, dst[i], dst_fold_case) || path_at_or_below(dst[i], dir, dst_fold_case) ||
        path_at_or_below(real, src_project, src_fold_case) || path_at_or_below(src_project, real, src_fold_case)) {
      why = "overlaps the project";
      goto fail;
    }
    if (!snapshot_source && path_at_or_below(real, work, dst_fold_case)) {
      why = "lies in the work directory";
      goto fail;
    }
    memcpy(src[i], real, strlen(real) + 1);
    if (S_ISDIR(fst[i].st_mode) && build_clone_excludes(NULL, src[i], workdir, &sets[i])) {
      why = "cannot exclude the work directory";
      goto fail;
    }
    /* A snapshot has already been filtered. Use the same relative exclusions
       for the original copy and the fingerprint, even under a bulk-copied directory. */
    for (size_t j = 0; !snapshot_source && j < cfg->resolved_output_count; j++) {
      const char *out = cfg->resolved_outputs[j];
      if (path_at_or_below(real, out, src_fold_case)) {
        why = "overlaps an output path";
        goto fail;
      }
      if (!path_at_or_below(out, real, src_fold_case)) continue;
      const char *suffix = out + strlen(real) + 1;
      if (strlen(suffix) >= TMT_CLONE_EXCLUDE_LEN) {
        why = "output path too long to exclude";
        goto fail;
      }
      memcpy(sets[i].items[sets[i].count++], suffix, strlen(suffix) + 1);
    }
    /* Parents must be created before explicitly requested children excluded by default. */
    int k = i;
    while (k && strlen(dst[order[k-1]]) > strlen(dst[i])) { order[k] = order[k-1]; k--; }
    order[k] = i;
  }
  for (i = 0; entries && i < count; i++) {
    why = "cannot be fingerprinted";
    double start = tmt_now_sec();
    snprintf(failed, sizeof(failed), "%s", src[i]);
    include_scan scan = {cfg, src[i], src_project, &project_excludes, cfg->clone_includes[i], &sets[i], entries,
                         failed, start, start};
    int fd = fds[i];
    fds[i] = -1;
    if (fingerprint_include(fd, &fst[i], &scan, src[i], "", 0)) goto fail;
  }
  bool copied[TMT_CLONE_INCLUDE_MAX] = {false};
  for (int k = 0; root && k < count; k++) {
    i = order[k];
    why = "cannot be copied";
    bool covered = false;
    for (int h = 0; h < k; h++) {
      int j = order[h];
      if (!copied[j] || !path_at_or_below(dst[i], dst[j], dst_fold_case) ||
          !path_at_or_below(src[i], src[j], src_fold_case)) continue;
      const char *suffix = dst[i] + strlen(dst[j]);
      if (!*suffix || !S_ISDIR(fst[j].st_mode)) continue;
      if (exclude_relation(&sets[j], suffix + 1) != TMT_CLONE_SKIP) { covered = true; break; }
    }
    if (covered) continue;
    for (char *p = dst[i] + strlen(root) + 1; (p = strchr(p, '/')); p++) {
      *p = 0;
      struct stat st;
      if (mkdir(dst[i], 0700) && (errno != EEXIST || lstat(dst[i], &st) || !S_ISDIR(st.st_mode))) goto fail;
      *p = '/';
    }
    struct stat existing;
    if (!lstat(dst[i], &existing)) { why = "collides with an existing path in the copy"; goto fail; }
    if (errno != ENOENT) goto fail;
    if (S_ISDIR(fst[i].st_mode)) {
      if (mkdir(dst[i], 0700)) goto fail;
      int fd = fds[i];
      fds[i] = -1; /* clone_dir_filtered consumes fd */
      if (clone_dir_filtered(fd, src[i], dst[i], "", &sets[i])) goto fail;
      copy_dir_attributes(dst[i], &fst[i]);
    } else if (copy_include_file(fds[i], dst[i], &fst[i])) goto fail;
    copied[i] = true;
  }
  why = NULL;
fail:
  if (why && failed[0]) snprintf(detail, 256, "clone_include '%.64s' %s: %.145s", cfg->clone_includes[i], why, failed);
  else if (why) snprintf(detail, 256, "clone_include '%.190s' %s", cfg->clone_includes[i], why);
  for (int k = 0; k < count; k++) if (fds[k] >= 0) close(fds[k]);
  free(sets);
  free(src);
  free(dst);
  return why ? -1 : 0;
}

int tmt_source_replay_validate_includes(const tmt_config *cfg, const char *abs_proj, const char *workdir,
                                        tmt_strbuf *entries, char *err, size_t err_cap) {
  char detail[256];
  if (!clone_includes(cfg, abs_proj, workdir, NULL, abs_proj, false, entries, detail)) return 0;
  snprintf(err, err_cap, "%s", detail);
  return -1;
}

const char *tmt_source_replay_take_snapshot(const tmt_config *cfg, const char *abs_proj, const char *workdir) {
  clone_exclude_set excludes;
  char detail[256];
  if (build_clone_excludes(cfg, abs_proj, workdir, &excludes) != 0 ||
      !make_copy_dir(cfg, workdir, "pristine", abs_proj, g_snapshot_root, g_snapshot, detail)) {
    g_snapshot_root[0] = g_snapshot[0] = '\0';
    return NULL;
  }
  if (clone_project(abs_proj, g_snapshot, &excludes) != 0 ||
      clone_includes(cfg, abs_proj, workdir, g_snapshot_root, g_snapshot, false, NULL, detail)) {
    tmt_source_replay_drop_snapshot();
    return NULL;
  }
  if (!cfg->source_only && cfg->profile != TMT_PROFILE_SOURCE_ONLY) {
    each_logged_output(cfg, abs_proj, 'O', unlink_in_copy, g_snapshot);
    drop_marked_binaries(cfg, abs_proj, g_snapshot, "");
  }
  return g_snapshot;
}

void tmt_source_replay_drop_snapshot(void) {
  if (g_snapshot_root[0]) (void)tmt_runner_rm_rf_safe(g_snapshot_root);
  g_snapshot_root[0] = g_snapshot[0] = '\0';
  free(g_checked);
  g_checked = NULL;
  g_checked_count = 0;
}

/* ---- One copy ---- */

typedef struct {
  char root[1280];   /* <workdir>/iso-XXXXXX: this replay's alone, so ../out lies in it as well */
  char dir[1280];    /* the copy in it, named as the project is */
  char record[1320]; /* what the compiler wrapper saw */
} replay_copy;

static void remove_copy(replay_copy *c) {
  (void)unlink(c->record);
  if (!tmt_runner_rm_rf_safe(c->root)) {
    fprintf(stderr, "targeted-mutation-c: note: could not remove all of the build copy %s (something mounted or "
                    "protected in it?)\n", c->root);
  }
}

/* Puts #error in front of a source of the copy */
static bool break_source(const char *iso_dir, const char *file) {
  static const char line[] = "#error tmtc looks whether this file is read\n";
  char path[PATH_MAX];
  size_t len = 0;
  char *text = join_path(path, sizeof(path), iso_dir, file) ? tmt_read_file(path, &len) : NULL;
  tmt_strbuf out;
  sb_init(&out);
  wait_past_outputs_built_second();
  bool ok = text && sb_append(&out, line, sizeof(line) - 1) == 0 && sb_append(&out, text, len) == 0 &&
            tmt_write_file_atomic(path, out.data, out.len) == 0;
  sb_free(&out);
  free(text);
  return ok;
}

static int prepare_copy(const tmt_config *cfg, const char *abs_proj, const char *workdir,
                        const tmt_mutant *m, replay_copy *c, uint32_t *out_verdict,
                        char out_evidence[32], char out_detail[256]) {
  const char *why = NULL;
  clone_exclude_set excludes;
  *out_verdict = TMT_V_ERROR;
  snprintf(out_evidence, 32, "source-replay");
  if (!make_copy_dir(cfg, workdir, "iso", abs_proj, c->root, c->dir, out_detail)) {
    return -1;
  }
  snprintf(c->record, sizeof(c->record), "%s.rec", c->root);
  if (build_clone_excludes(cfg, abs_proj, workdir, &excludes) != 0) {
    why = "the work directory lies in the project but cannot be left out of the build copy (use a shorter path outside it)";
  } else if (m && exclude_relation(&excludes, m->file) == TMT_CLONE_SKIP) {
    why = "mutated source lies in a path left out of the build copy (clone_exclude)";
  } else if (clone_project(g_snapshot[0] ? g_snapshot : abs_proj, c->dir, &excludes) != 0) {
    why = "failed to clone isolated workspace";
  } else if (clone_includes(cfg, g_snapshot[0] ? g_snapshot : abs_proj, workdir, c->root, c->dir,
                            g_snapshot[0] != 0, NULL, out_detail)) {
    remove_copy(c);
    return -1;
  } else if (!m && g_break_file && !break_source(c->dir, g_break_file)) {
    why = "cannot change a source of the build copy";
  }
  if (why) {
    snprintf(out_detail, 256, "%s", why);
    remove_copy(c);
    return -1;
  }
  if (!m) touch_sources_in_copy(c->dir);
  if (m && apply_mutant_in_copy(cfg, abs_proj, c->dir, m, out_verdict, out_evidence, out_detail) != 0) {
    remove_copy(c);
    return -1;
  }
  return 0;
}

/* ---- What the compiler wrapper saw of a build ---- */

typedef struct {
  size_t entries;
  bool original_target; /* it compiled the mutated source of the project itself */
  bool copy_compiled;   /* it compiled some source of the copy */
  bool target_compiled; /* the mutated one among them */
  char foreign_out[200]; /* the first output refused, outside the copy ("" for none) */
  bool signals;          /* it refused the mutated source, which the build had changed */
  char signal_call[32];  /* what that calls ("": it could not be checked) */
} build_record;

static bool path_in(const char *path, const char *dir) {
  size_t n = strlen(dir);
  return strncmp(path, dir, n) == 0 && (path[n] == '/' || path[n] == '\0');
}

/* The file as a resolved path below dir (the name itself when it does not resolve) */
static void resolved_below(const char *dir, const char *file, char out[PATH_MAX]) {
  char joined[PATH_MAX];
  if (!join_path(joined, sizeof(joined), dir, file)) out[0] = '\0';
  else if (!realpath(joined, out)) snprintf(out, PATH_MAX, "%s", joined);
}

/* In the check of the copy: a source read from the project itself counts so, whoever else reads the
   copy's */
static void note_source_uses(const char *path, const char *abs_proj, const char *real_copy) {
  for (size_t i = 0; i < g_checked_count; i++) {
    char at[PATH_MAX];
    resolved_below(real_copy, g_checked[i].file, at);
    if (strcmp(path, at) == 0 && g_checked[i].use == SOURCE_USE_UNKNOWN) g_checked[i].use = SOURCE_USE_COPY;
    resolved_below(abs_proj, g_checked[i].file, at);
    if (strcmp(path, at) == 0) g_checked[i].use = SOURCE_USE_ORIGINAL;
  }
}

static build_record read_build_record(const replay_copy *c, const char *abs_proj, const char *real_copy, const tmt_mutant *m) {
  build_record r;
  memset(&r, 0, sizeof(r));
  char copy_target[PATH_MAX] = "", orig_target[PATH_MAX] = "";
  if (m) {
    resolved_below(real_copy, m->file, copy_target);
    resolved_below(abs_proj, m->file, orig_target);
  }
  size_t len = 0;
  char *text = tmt_read_file(c->record, &len);
  for (char *line = text, *nl; line && *line; line = nl ? nl + 1 : NULL) {
    nl = strchr(line, '\n');
    if (nl) *nl = '\0';
    char *tab = strchr(line, '\t');
    if (tab) *tab = '\0';
    if (strcmp(line, "FOREIGN_OUT") == 0) {
      r.entries++;
      if (tab && !r.foreign_out[0]) snprintf(r.foreign_out, sizeof(r.foreign_out), "%s", tab + 1);
    } else if (strcmp(line, "SIGNAL") == 0) {
      r.signals = true;
      snprintf(r.signal_call, sizeof(r.signal_call), "%s", tab ? tab + 1 : "");
    } else if (strcmp(line, "DEP") == 0) {
      if (tab && !m) note_source_uses(tab + 1, abs_proj, real_copy);
    } else if (line[0]) {
      r.entries++;
      r.copy_compiled |= path_in(line, real_copy);
      r.target_compiled |= m && strcmp(line, copy_target) == 0;
      r.original_target |= m && strcmp(line, orig_target) == 0;
      if (!m) note_source_uses(line, abs_proj, real_copy);
    }
  }
  free(text);
  return r;
}

/* ---- The check of the copy ---- */

/* The directory of a configured CMake build in the project, relative to it: its cache names the
   project's full path, and a copy of it builds the original (false when there is none) */
static bool cmake_build_dir(const char *dir, const char *rel_dir, int depth, char *out, size_t cap) {
  char path[PATH_MAX];
  if (rel_dir[0] && join_path(path, sizeof(path), dir, "CMakeCache.txt") && access(path, F_OK) == 0) {
    snprintf(out, cap, "%s", rel_dir);
    return true;
  }
  DIR *d = depth < 2 ? opendir(dir) : NULL;
  bool found = false;
  struct dirent *de;
  while (d && !found && (de = readdir(d)) != NULL) {
    char rel[PATH_MAX];
    struct stat st;
    if (de->d_name[0] == '.' || !join_path(path, sizeof(path), dir, de->d_name) ||
        !join_path(rel, sizeof(rel), rel_dir, de->d_name) || lstat(path, &st) != 0 || !S_ISDIR(st.st_mode)) continue;
    found = cmake_build_dir(path, rel, depth + 1, out, cap);
  }
  if (d) closedir(d);
  return found;
}

/* What to try when the copy does not behave as the project */
static void copy_advice(const tmt_config *cfg, const char *abs_proj, char *out, size_t cap) {
  char build[TMT_CLONE_EXCLUDE_LEN], clean[TMT_CLONE_EXCLUDE_LEN];
  if (cmake_build_dir(g_snapshot[0] ? g_snapshot : abs_proj, "", 0, build, sizeof(build))) {
    tmt_sanitize_terminal(build, clean, sizeof(clean));
    snprintf(out, cap, "%s holds a configured CMake build (CMakeCache.txt), which names the project's full path: "
                       "leave it out with --clone-exclude %s", clean, clean);
  } else if (cfg->clone_exclude_count > 0) {
    snprintf(out, cap, "a path left out with clone_exclude is likely needed by the build or the tests");
  } else if (cfg->clone_include_count) {
    snprintf(out, cap, "check that clone_include covers the dependencies outside the project");
  } else {
    snprintf(out, cap, "the copy holds the project directory alone, without .git: a file beside it (../), .git or an "
                       "absolute path is likely needed. Use --clone-include (clone_include) for paths beside the project");
  }
}

/* A file that says how to build: a makefile, a ninja or CMake file, a script. A report or a log that names
   the project says nothing of what the build reads */
static bool describes_build(const char *name, const struct stat *st) {
  static const char *const k_names[] = { "makefile", "gnumakefile", "justfile", "cmakecache.txt", "cmakelists.txt" };
  static const char *const k_ends[] = { ".mk", ".mak", ".make", ".ninja", ".cmake", ".sh", ".inc", ".rsp" };
  if (st->st_mode & (S_IXUSR | S_IXGRP | S_IXOTH)) return true;
  for (size_t i = 0; i < sizeof(k_names) / sizeof(k_names[0]); i++) {
    if (strcasecmp(name, k_names[i]) == 0) return true;
  }
  size_t n = strlen(name);
  for (size_t i = 0; i < sizeof(k_ends) / sizeof(k_ends[0]); i++) {
    size_t e = strlen(k_ends[i]);
    if (n > e && strcasecmp(name + n - e, k_ends[i]) == 0) return true;
  }
  return false;
}

/* Whether one of them holds the project's full path */
static bool files_name_project(const char *dir, const char *abs_proj, int depth) {
  DIR *d = opendir(dir);
  bool found = false;
  struct dirent *de;
  while (d && !found && (de = readdir(d)) != NULL) {
    char path[PATH_MAX];
    struct stat st;
    size_t len = 0;
    if (de->d_name[0] == '.' ||
        !join_path(path, sizeof(path), dir, de->d_name) || lstat(path, &st) != 0) continue;
    if (S_ISDIR(st.st_mode)) {
      found = depth < 3 && files_name_project(path, abs_proj, depth + 1);
    } else if (S_ISREG(st.st_mode) && st.st_size <= 1024 * 1024 && describes_build(de->d_name, &st)) {
      char *text = tmt_read_file(path, &len);
      found = text && !memchr(text, '\0', len) && strstr(text, abs_proj);
      free(text);
    }
  }
  if (d) closedir(d);
  return found;
}

static bool baseline_compiled(const char *abs_proj, const char *workdir, const char *file, bool *wrapped);

/* A source the copy's build does not read: does it read the project's instead? */
static source_use unread_source_use(const tmt_config *cfg, const char *abs_proj, const char *workdir, const char *file) {
  bool wrapped = false;
  if (baseline_compiled(abs_proj, workdir, file, &wrapped) || strstr(cfg->build_cmd, abs_proj) ||
      strstr(cfg->test_cmd, abs_proj) || files_name_project(g_snapshot[0] ? g_snapshot : abs_proj, abs_proj, 0)) {
    return SOURCE_USE_HIDDEN;
  }
  if (!cfg->quiet) {
    char clean[600];
    tmt_sanitize_terminal(file, clean, sizeof(clean));
    fprintf(stderr, "[tmtc] warning: neither the build nor the tests in a build copy read %s: its mutants survive "
                    "whatever they change\n", clean);
  }
  return SOURCE_USE_NONE;
}

/* The sources no compile was seen to read: whether the build or the tests of a copy fail when the source
   cannot be compiled tells whether they read it (a compiler that is not run as $CC, a header only a test
   includes) */
static void probe_unseen_sources(const tmt_config *cfg, const char *abs_proj, const char *workdir, double timeout_sec) {
  for (size_t i = 0; i < g_checked_count && !tmt_runner_interrupted(NULL); i++) {
    if (g_checked[i].use != SOURCE_USE_UNKNOWN) continue;
    uint32_t verdict = 0;
    char evidence[32] = "", detail[256] = "";
    g_break_file = g_checked[i].file;
    int rc = tmt_source_replay_mutant(cfg, abs_proj, workdir, 0, timeout_sec, NULL, &verdict, evidence, detail, NULL, NULL, NULL);
    g_break_file = NULL;
    if (rc != 0) continue;
    if (verdict == TMT_V_SOURCE_SURVIVOR) g_checked[i].use = unread_source_use(cfg, abs_proj, workdir, g_checked[i].file);
    else if (verdict == TMT_V_NON_VIABLE || verdict == TMT_V_KILLED) g_checked[i].use = SOURCE_USE_COPY;
  }
}

/* Said once: the mutants of these sources get no verdict */
static void report_original_sources(const tmt_config *cfg, const char *abs_proj) {
  size_t n = 0;
  const char *first = NULL;
  for (size_t i = 0; i < g_checked_count; i++) {
    if (g_checked[i].use != SOURCE_USE_ORIGINAL && g_checked[i].use != SOURCE_USE_HIDDEN) continue;
    if (n++ == 0) first = g_checked[i].file;
  }
  if (n == 0) return;
  char clean[600], build[TMT_CLONE_EXCLUDE_LEN], advice[400];
  if (cmake_build_dir(g_snapshot[0] ? g_snapshot : abs_proj, "", 0, build, sizeof(build))) {
    copy_advice(cfg, abs_proj, advice, sizeof(advice));
  } else {
    snprintf(advice, sizeof(advice), "name files relative to the project in the build and the tests");
  }
  tmt_sanitize_terminal(first, clean, sizeof(clean));
  fprintf(stderr, "targeted-mutation-c: error: in a build copy, the build or the tests still read %zu mutated source%s of "
                  "the project itself (first: %s): %s\n", n, n == 1 ? "" : "s", clean, advice);
}

static bool list_checked_sources(const char *const *files, size_t count) {
  free(g_checked);
  g_checked_count = 0;
  g_checked = (checked_source *)calloc(count + 1, sizeof(*g_checked));
  if (!g_checked) return false;
  for (size_t i = 0; i < count; i++) snprintf(g_checked[g_checked_count++].file, sizeof(g_checked[0].file), "%s", files[i]);
  return true;
}

static bool baseline_log_target(const tmt_config *cfg, char *err, size_t cap) {
  if (tmt_config_check_outputs(cfg, err, cap) != 0) return false;
  struct stat st;
  if (lstat(cfg->sanitizer_baseline_log, &st) == 0) {
    if (S_ISREG(st.st_mode)) return true;
    snprintf(err, cap, "not a regular file (symlinks are refused)");
  } else {
    if (errno == ENOENT) return true;
    snprintf(err, cap, "lstat: %s", strerror(errno));
  }
  return false;
}

static bool save_baseline_log(const tmt_config *cfg, tmt_output_capture *log, const char *detail,
                              char *err, size_t cap) {
  const char *path = cfg->sanitizer_baseline_log;
  if (!baseline_log_target(cfg, err, cap)) return false;
  if (log->failed || fseek(log->out.file, 0, SEEK_SET) || fseek(log->err.file, 0, SEEK_SET)) {
    snprintf(err, cap, "output capture failed");
    return false;
  }
  char tmp[sizeof(cfg->sanitizer_baseline_log) + 64];
  const char *slash = strrchr(path, '/');
  int prefix = slash ? (int)(slash - path + 1) : 0;
  int fd = -1;
  for (int attempt = 0; attempt < 100; attempt++) {
    snprintf(tmp, sizeof(tmp), "%.*s.tmt-log-%ld-%d", prefix, path, (long)getpid(), attempt);
    if (strcmp(tmp, path) == 0) continue;
    fd = open(tmp, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
    if (fd >= 0 || errno != EEXIST) break;
  }
  if (fd < 0) {
    snprintf(err, cap, "create temporary log: %s", strerror(errno));
    return false;
  }
  FILE *fp = fdopen(fd, "w");
  if (!fp) {
    snprintf(err, cap, "fdopen: %s", strerror(errno));
    close(fd);
    unlink(tmp);
    return false;
  }
  const tmt_proc_result *r = &log->result;
  bool ok = fprintf(fp, "phase: %s\ncommand: %s\nexit_code: %d\nterm_sig: %d\ntimed_out: %s\n",
                    log->phase, log->command, r->exit_code, r->term_sig, r->timed_out ? "true" : "false") >= 0;
  if (ok && detail && *detail) ok = fprintf(fp, "detail: %s\n", detail) >= 0;
  if (ok && r->spawn_failed) {
    ok = fputs("spawn_failed: true\n", fp) >= 0;
    if (ok && r->failure_step) ok = fprintf(fp, "failure_step: %s\n", r->failure_step) >= 0;
    if (ok && r->failure_errno) ok = fprintf(fp, "failure_errno: %d\n", r->failure_errno) >= 0;
  }
  tmt_log_stream *streams[] = {&log->out, &log->err};
  for (size_t i = 0; ok && i < 2; i++) {
    tmt_log_stream *s = streams[i];
    const char *name = i ? "stderr" : "stdout";
    ok = (s->truncated ? fprintf(fp, "\n--- %s (truncated at %u bytes) ---\n", name, TMT_LOG_LIMIT)
                       : fprintf(fp, "\n--- %s ---\n", name)) >= 0;
    char buf[16384];
    size_t n;
    while (ok && (n = fread(buf, 1, sizeof(buf), s->file)) != 0) ok = fwrite(buf, 1, n, fp) == n;
    if (ferror(s->file)) ok = false;
  }
  int failure = ok ? 0 : errno;
  if (fclose(fp) != 0) {
    failure = errno;
    ok = false;
  }
  if (!ok) {
    snprintf(err, cap, "write temporary log: %s", strerror(failure ? failure : EIO));
  } else if (!tmt_runner_interrupted(NULL) && baseline_log_target(cfg, err, cap) && !tmt_runner_interrupted(NULL)) {
    if (rename(tmp, path) == 0) return true;
    snprintf(err, cap, "rename: %s", strerror(errno));
  }
  unlink(tmp);
  return false;
}

int tmt_source_replay_check_copy(const tmt_config *cfg, const char *abs_proj, const char *workdir,
                                 double timeout_sec, const char *timeout_flag, tmt_copy_failure *failure,
                                 const char *const *touch_files, size_t touch_count,
                                 bool sanitizer, double *test_sec, char *log_written, size_t log_written_cap,
                                 char *err, size_t err_cap) {
  uint32_t verdict = 0;
  char evidence[32] = "", detail[256] = "";
  if (!sanitizer && !list_checked_sources(touch_files, touch_count)) {
    snprintf(err, err_cap, "out of memory listing the sources to check in a build copy");
    return -1;
  }
  g_touch_files = touch_files;
  g_touch_count = touch_count;
  g_check_sanitizer = sanitizer;
  if (log_written_cap) log_written[0] = 0;
  tmt_output_capture log = {0};
  if (sanitizer && cfg->sanitizer_baseline_log[0]) check_capture = &log;
  g_check_tail[0] = '\0';
  int rc = tmt_source_replay_mutant(cfg, abs_proj, workdir, 0, timeout_sec, NULL, &verdict, evidence, detail, test_sec, NULL, NULL);
  if (failure) failure->timed_out = verdict == TMT_V_TIMEOUT;
  bool passed = rc == 0 && verdict == TMT_V_SOURCE_SURVIVOR;
  check_capture = NULL;
  if (verdict == TMT_V_TIMEOUT) {
    const char *flag = timeout_flag ? timeout_flag
                     : (sanitizer ? "--sanitizer-baseline-timeout" : "--timeout");
    snprintf(detail, sizeof(detail), "the tests ran past their time limit of %g s (raise it with %s <SEC>)",
             timeout_sec, flag);
  }
  if (tmt_sanitizer_baseline_log_should_write(log.phase != NULL, passed, tmt_runner_interrupted(NULL))) {
    char reason[1024] = "";
    if (save_baseline_log(cfg, &log, detail, reason, sizeof(reason))) {
      if (log_written_cap) snprintf(log_written, log_written_cap, "%s", cfg->sanitizer_baseline_log);
    } else if (!tmt_runner_interrupted(NULL)) {
      char clean[600], why[1024];
      tmt_sanitize_terminal(reason, why, sizeof(why));
      tmt_sanitize_terminal(cfg->sanitizer_baseline_log, clean, sizeof(clean));
      fprintf(stderr, "targeted-mutation-c: warning: could not save sanitizer baseline log to %s: %s\n", clean, why);
    }
  }
  if (log.out.file) fclose(log.out.file);
  if (log.err.file) fclose(log.err.file);
  if (passed && !sanitizer) {
    probe_unseen_sources(cfg, abs_proj, workdir, timeout_sec);
    report_original_sources(cfg, abs_proj);
  }
  g_touch_files = NULL;
  g_touch_count = 0;
  g_check_sanitizer = false;
  if (passed) return 0;
  if (!strncmp(detail, "clone_include ", 14)) {
    snprintf(err, err_cap, "%s", detail);
    return -1;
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
             "what the sanitizer reports, or the sanitizer build, before survivors can be re-run in it%s", what,
             verdict != TMT_V_TIMEOUT && !cfg->clone_include_count
                 ? ". Use --clone-include (clone_include) for files beside the project" : "");
  } else {
    char advice[400];
    copy_advice(cfg, abs_proj, advice, sizeof(advice));
    snprintf(err, err_cap,
             "the unmutated project does not build and pass its tests in the build copy (%s); %s", what, advice);
    if (!strncmp(g_check_tail, "log: ", 5)) {
      size_t used = strlen(err);
      if (used < err_cap) snprintf(err + used, err_cap - used, ". %s", g_check_tail);
      if (failure) {
        const char *tail = strstr(g_check_tail, " Last output: ");
        if (tail) {
          size_t len = strlen(tail);
          const char *end = tail + (len > 80 ? len - 80 : 0);
          while (((unsigned char)*end & 0xc0) == 0x80) end++;
          snprintf(failure->detail, sizeof(failure->detail), "%.100s; %.*s %s", what,
                   (int)(tail - g_check_tail), g_check_tail, end);
        }
      }
      return -1;
    }
  }
  size_t used = strlen(err);
  if (g_check_tail[0] && used + 1 < err_cap) snprintf(err + used, err_cap - used, ". Last output: %s", g_check_tail);
  return -1;
}

tmt_proof_result tmt_proof_trial(const tmt_config *cfg, const char *abs_proj, const char *workdir,
                                 const tmt_mutant *m, bool control, char detail[256]) {
  replay_copy copy;
  char evidence[32];
  uint32_t verdict = 0;
  if (prepare_copy(cfg, abs_proj, workdir, control ? NULL : m, &copy, &verdict, evidence, detail) != 0)
    return TMT_PROOF_UNKNOWN;
  if (control) {
    /* Make incremental proofs rebuild the same input as the mutant trial. */
    char path[PATH_MAX];
    wait_past_outputs_built_second();
    if (!join_path(path, sizeof(path), copy.dir, m->file) ||
        utimensat(AT_FDCWD, path, NULL, AT_SYMLINK_NOFOLLOW) != 0) {
      remove_copy(&copy);
      snprintf(detail, 256, "cannot touch proof input");
      return TMT_PROOF_UNKNOWN;
    }
  }
  tmt_proc_result r = {0};
  const char *env[] = {NULL};
  tmt_setup_progress phase = tmt_setup_start(cfg, control ? "proof-baseline" : "proof", 1);
  int rc = tmt_runner_exec_setup(&phase, cfg->proof_cmd, copy.dir, env, cfg->build_timeout_sec,
                                 cfg->kill_grace_sec, cfg->network_none, &r);
  remove_copy(&copy);
  if (rc || r.spawn_failed) {
    tmt_process_failure(detail, "proof", &r);
    return TMT_PROOF_UNKNOWN;
  }
  snprintf(detail, 256, "proof exit=%d signal=%d timed_out=%d", r.exit_code, r.term_sig, r.timed_out);
  if (r.timed_out || r.term_sig) return TMT_PROOF_UNKNOWN;
  if (r.exit_code == 0) return TMT_PROOF_PASS;
  return r.exit_code == cfg->proof_failure_exit ? TMT_PROOF_FAIL : TMT_PROOF_UNKNOWN;
}

static const char k_original_source_read[] =
    "isolated build compiled original project source instead of mutated copy (absolute path in build files)";

/* Whether the baseline compiled the file itself through $CC; *wrapped: whether it compiled any */
static bool baseline_compiled(const char *abs_proj, const char *workdir, const char *file, bool *wrapped) {
  char path[1280], target[PATH_MAX];
  snprintf(path, sizeof(path), "%s/baseline-tus.txt", workdir);
  size_t len = 0;
  char *units = tmt_read_file(path, &len);
  bool found = false;
  *wrapped = units && len > 0;
  resolved_below(abs_proj, file, target);
  for (char *line = units, *nl; line && *line && !found; line = nl ? nl + 1 : NULL) {
    nl = strchr(line, '\n');
    if (nl) *nl = '\0';
    found = strcmp(line, target) == 0;
  }
  free(units);
  return found;
}

/* A build that passed without the mutated source: true with the reason. Asked only when the check of the
   copy did not tell whether the build reads it */
static bool target_left_unbuilt(const tmt_config *cfg, const char *abs_proj, const char *workdir, const tmt_mutant *m,
                                const build_record *rec, char why[256]) {
  if (rec->target_compiled) return false;
  bool wrapped = false, was_compiled = baseline_compiled(abs_proj, workdir, m->file, &wrapped);
  why[0] = '\0';
  if (rec->entries == 0) {
    /* The baseline compiled through the wrapper, this rebuild nothing at all (make saw an absolute path
       as up to date) */
    if (wrapped && cfg->source_cc[0]) {
      snprintf(why, 256, "isolated build succeeded without recompiling the mutated copy (check for absolute paths in build files)");
    }
  } else if (was_compiled) {
    /* Another unit was compiled, and the target's stale object used again */
    snprintf(why, 256, "isolated build compiled other files but did not recompile mutated target '%.150s'", m->file);
  }
  return why[0] != '\0';
}

/* Builds and tests a prepared copy */
static int replay_in_copy(const tmt_config *cfg, const char *abs_proj, const char *workdir, const replay_copy *copy,
                          double timeout_sec, const tmt_mutant *m, uint32_t *out_verdict, char out_evidence[32],
                          char out_detail[256], double *test_sec, double *build_sec, tmt_compile_list *list, int *fixture_stdout) {
  const char *iso_dir = copy->dir;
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
  char real_iso[PATH_MAX] = "", orig_target[PATH_MAX] = "";
  char env_rec[1400], env_orig_root[PATH_MAX + 32], env_copy_root[PATH_MAX + 32], env_out_root[1320], env_target[PATH_MAX + 32];
  if (!realpath(iso_dir, real_iso)) snprintf(real_iso, sizeof(real_iso), "%s", iso_dir);
  snprintf(env_orig_root, sizeof(env_orig_root), "TMT_REPLAY_ORIG_ROOT=%s", abs_proj);
  snprintf(env_copy_root, sizeof(env_copy_root), "TMT_REPLAY_COPY_ROOT=%s", real_iso);
  snprintf(env_out_root, sizeof(env_out_root), "TMT_REPLAY_OUT_ROOT=%s", copy->root);
  if (m) resolved_below(abs_proj, m->file, orig_target);
  snprintf(env_target, sizeof(env_target), "TMT_REPLAY_TARGET=%s", orig_target);
  snprintf(env_rec, sizeof(env_rec), "TMT_REPLAY_RECORD_FILE=%s", copy->record);
  char copy_target[PATH_MAX] = "", env_signal[PATH_MAX + 32];
  if (m && !cfg->allow_signal_code) resolved_below(real_iso, m->file, copy_target);
  snprintf(env_signal, sizeof(env_signal), "TMT_REPLAY_SIGNAL_TARGET=%s", copy_target);
  /* Messages in English, the rest of the locale as it was: whether a process of the build was
     stopped by a signal is read from what make and the compiler drivers print. LC_ALL would
     override LC_MESSAGES: it is emptied (an empty value counts as unset) and its value given to
     each of the other categories, so that none falls back to another inherited LC_* */
  static const char *const k_categories[] = { "LANG", "LC_CTYPE", "LC_COLLATE", "LC_NUMERIC", "LC_TIME",
                                              "LC_MONETARY", "LC_PAPER", "LC_NAME", "LC_ADDRESS",
                                              "LC_TELEPHONE", "LC_MEASUREMENT", "LC_IDENTIFICATION" };
  enum { NCAT = sizeof(k_categories) / sizeof(k_categories[0]) };
  char cat_env[NCAT][300];
  const char *benv[NCAT + 12];
  size_t nb = 0;
  benv[nb++] = env_cc;
  benv[nb++] = env_cxx;
  benv[nb++] = env_orig_root;
  benv[nb++] = env_copy_root;
  benv[nb++] = env_out_root;
  benv[nb++] = env_target;
  benv[nb++] = env_rec;
  benv[nb++] = env_signal;
  if (!m && !g_check_sanitizer && !g_break_file) benv[nb++] = "TMT_REPLAY_LIST_DEPS=1";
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
  if (!m) {
    phase = tmt_setup_start(cfg, g_check_sanitizer ? "sanitizer-build" : "copy-build", 1);
    phase.fixture_stdout = fixture_stdout;
    phase.capture = check_capture;
    phase.failure_log = !g_check_sanitizer && !g_break_file;
  }
  if (tmt_runner_exec_build(m ? NULL : &phase, list, m ? m->file : NULL, cfg->build_cmd, iso_dir, benv, cfg->build_timeout_sec, cfg->kill_grace_sec, cfg->network_none, &bres) != 0 || bres.spawn_failed) {
    *out_verdict = TMT_V_ERROR;
    snprintf(out_evidence, 32, "source-replay");
    keep_check_tail(m, &bres);
    tmt_process_failure(out_detail, "isolated build", &bres);
    return -1;
  }
  if (build_sec) *build_sec = bres.elapsed_sec;

  /* What the wrapper saw counts before the exit code: a refused command fails the build */
  build_record rec = read_build_record(copy, abs_proj, real_iso, m);
  bool built = bres.exit_code == 0 && !bres.timed_out && bres.term_sig == 0;
  char unbuilt[256];
  if (rec.signals) {
    signal_refusal(rec.signal_call, unbuilt);
  } else if (rec.foreign_out[0]) {
    snprintf(unbuilt, sizeof(unbuilt), "the isolated build writes outside its copy (%.150s): name outputs relative to "
             "the project", rec.foreign_out);
  } else if (rec.original_target) {
    snprintf(unbuilt, sizeof(unbuilt), "%s", k_original_source_read);
  } else if (!m || !built || cfg->sanitizer_replay || source_use_of(m->file) != SOURCE_USE_UNKNOWN ||
             !target_left_unbuilt(cfg, abs_proj, workdir, m, &rec, unbuilt)) {
    unbuilt[0] = '\0';
  }
  if (unbuilt[0]) {
    keep_check_tail(m, &bres);
    *out_verdict = TMT_V_ERROR;
    snprintf(out_evidence, 32, "source-replay");
    snprintf(out_detail, 256, "%s", unbuilt);
    return 0;
  }
  if (bres.exit_code != 0 || bres.timed_out) keep_check_tail(m, &bres);
  if (bres.timed_out) {
    /* Out of time is not a compiler that rejected the mutant: no verdict, and the run is incomplete
       (a cold rebuild or a loaded machine runs past the limit) */
    *out_verdict = TMT_V_ERROR;
    snprintf(out_evidence, 32, "source-replay");
    snprintf(out_detail, 256, "the build ran past its time limit of %g s (raise it with --build-timeout <SEC> or "
                              "build_timeout in tmt.toml)", cfg->build_timeout_sec);
    return 0;
  }
  if (bres.term_sig != 0) {
    /* A build killed by a signal (out of memory, a stop from outside) is not a compiler that
       rejected the mutant */
    *out_verdict = TMT_V_ERROR;
    snprintf(out_evidence, 32, "source-replay");
    snprintf(out_detail, 256, "the isolated build was killed by signal %d", bres.term_sig);
    return 0;
  }
  if (bres.term_sig == 0 && (bres.exit_code == 126 || bres.exit_code == 127)) {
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
    *out_verdict = TMT_V_ERROR;
    snprintf(out_evidence, 32, "source-replay");
    snprintf(out_detail, 256, "a process of the isolated build was stopped by a signal (exit=%d)", bres.exit_code);
    return 0;
  }
  if (bres.exit_code != 0) {
    if (strstr(bres.stderr_tail, "tmt_rt_")) {
      /* An instrumented object linked into the plain program: nothing the mutation did */
      *out_verdict = TMT_V_ERROR;
      snprintf(out_evidence, 32, "source-replay");
      snprintf(out_detail, 256, "the isolated build linked an object of the instrumented build (tmt_rt_* undefined, "
                                "exit=%d); clean the project's build outputs and run again", bres.exit_code);
      return 0;
    }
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

  if (copy_target[0]) {
    /* A compiler that is not run as $CC, or a step after it, saw what the wrapper did not */
    size_t len = 0;
    char *text = tmt_read_file(copy_target, &len);
    const bool may_run = source_may_run(cfg, text, len, out_detail);
    free(text);
    if (!may_run) {
      *out_verdict = TMT_V_ERROR;
      snprintf(out_evidence, 32, "source-replay");
      return 0;
    }
  }

  tmt_proc_result tres;
  if (!m) {
    phase = tmt_setup_start(cfg, g_check_sanitizer ? "sanitizer-test" : "copy-test", 1);
    phase.fixture_stdout = fixture_stdout;
    phase.capture = check_capture;
    phase.failure_log = !g_check_sanitizer && !g_break_file;
  }
  int test_rc = m ? tmt_runner_exec(m, cfg->test_cmd, iso_dir, NULL, timeout_sec, cfg->kill_grace_sec, cfg->network_none, &tres)
                  : tmt_runner_exec_setup(&phase, cfg->test_cmd, iso_dir, NULL, timeout_sec, cfg->kill_grace_sec, cfg->network_none, &tres);
  if (test_rc != 0 || tres.spawn_failed) {
    *out_verdict = TMT_V_ERROR;
    snprintf(out_evidence, 32, "source-replay");
    keep_check_tail(m, &tres);
    tmt_process_failure(out_detail, "isolated test", &tres);
    return -1;
  }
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
    int cls = tmt_classify_test_exit(cfg, tres.exit_code, tres.term_sig, tres.resource_error);
    if (cls == TMT_TEST_EXIT_ERROR) {
      *out_verdict = TMT_V_ERROR;
      snprintf(out_evidence, 32, "source-replay");
      if (tres.resource_error) {
        snprintf(out_detail, 256, "test resource failure (exit=%d): %s", tres.exit_code, tres.resource_error);
      } else if (tres.term_sig == SIGKILL || (!tres.term_sig && tres.exit_code == 137)) {
        snprintf(out_detail, 256, "test stopped by SIGKILL or exit 137 (possible resource limit)");
      } else if (tres.term_sig != 0) {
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

int tmt_source_replay_mutant(const tmt_config *cfg, const char *abs_proj, const char *workdir,
                             size_t trial_idx, double timeout_sec, const tmt_mutant *m,
                             uint32_t *out_verdict, char out_evidence[32], char out_detail[256], double *test_sec, double *build_sec,
                             tmt_compile_list *list) {
  (void)trial_idx;
  source_use use = m && !cfg->sanitizer_replay ? source_use_of(m->file) : SOURCE_USE_UNKNOWN;
  if (use == SOURCE_USE_ORIGINAL || use == SOURCE_USE_HIDDEN) {
    /* Known without another build: what it would test is the unmutated source */
    *out_verdict = TMT_V_ERROR;
    snprintf(out_evidence, 32, "source-replay");
    snprintf(out_detail, 256, "%s", use == SOURCE_USE_ORIGINAL ? k_original_source_read
             : "neither the build nor the tests in a build copy read this file, and the build names the project by its "
               "full path: they test the unmutated original (name files relative to the project)");
    return 0;
  }
  replay_copy copy;
  if (prepare_copy(cfg, abs_proj, workdir, m, &copy, out_verdict, out_evidence, out_detail) != 0)
    return *out_verdict == TMT_V_NON_VIABLE ? 0 : -1;
  int fixture_stdout = -1;
  int rc = replay_in_copy(cfg, abs_proj, workdir, &copy, timeout_sec, m, out_verdict, out_evidence, out_detail, test_sec,
                          build_sec, list, &fixture_stdout);
  if (fixture_stdout >= 0) close(fixture_stdout);
  remove_copy(&copy);
  return rc;
}
