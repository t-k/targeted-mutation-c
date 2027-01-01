#define _POSIX_C_SOURCE 200809L
#define _XOPEN_SOURCE 700
#ifdef __APPLE__
#define _DARWIN_C_SOURCE
#else
#ifndef _DEFAULT_SOURCE
#define _DEFAULT_SOURCE
#endif
#endif

#include "tmt_internal.h"
#include "tmt_trace_policy.h"
#include "tmt_gate_policy.h"

#include <errno.h>
#include <fcntl.h>
#include <ctype.h>
#include <dirent.h>
#include <limits.h>
#include <stdatomic.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#ifdef __APPLE__
#include <sys/event.h>
#endif
#ifdef __linux__
#include <net/if.h>
#include <netinet/in.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#endif

static volatile sig_atomic_t g_interrupted_sig = 0;

/* ---- a TMPDIR of its own for each command ---- */

static bool g_private_tmpdir = true;
static char g_tmp_base[1024];
static bool g_tmp_relative; /* the inherited TMPDIR is a relative path */
static pthread_once_t g_tmp_once = PTHREAD_ONCE_INIT;

static void tmp_base_init(void) {
  /* Absolute: commands run in other directories than tmtc. A base that does not resolve leaves
     commands with the inherited TMPDIR (g_tmp_base stays empty). */
  const char *base = getenv("TMPDIR");
  if (!base || !base[0]) base = "/tmp";
  g_tmp_relative = base[0] != '/';
  char real[PATH_MAX];
  if (realpath(base, real) && strlen(real) < sizeof(g_tmp_base)) snprintf(g_tmp_base, sizeof(g_tmp_base), "%s", real);
}

const char *tmt_runner_tmp_base(void) {
  pthread_once(&g_tmp_once, tmp_base_init);
  return g_tmp_base;
}

void tmt_runner_set_private_tmpdir(bool on) {
  g_private_tmpdir = on;
}

/* Where the commands' own TMPDIRs go when not under the inherited TMPDIR (empty: under it): a
   directory of this run's own, <project>/.tmt-c-work/tmp/run.XXXXXX, held open so that neither
   creation nor removal goes through a path a command may have changed */
static char g_private_parent[1100];
static int g_private_parent_fd = -1;
static int g_private_dirs_fd[2] = {-1, -1}; /* <project>, <project>/.tmt-c-work */
static char g_private_run_name[32];
static bool g_private_made[2]; /* this run created .tmt-c-work, .tmt-c-work/tmp */
static struct stat g_private_made_id[2]; /* ... and which directories those were */
static atomic_uint g_private_seq;

static const char *private_parent(void) {
  return g_private_parent[0] ? g_private_parent : tmt_runner_tmp_base();
}

static void close_private(void) {
  if (g_private_parent_fd >= 0) close(g_private_parent_fd);
  for (int k = 0; k < 2; k++) {
    if (g_private_dirs_fd[k] >= 0) close(g_private_dirs_fd[k]);
    g_private_dirs_fd[k] = -1;
  }
  g_private_parent_fd = -1;
  g_private_parent[0] = '\0';
  g_private_run_name[0] = '\0';
  g_private_made[0] = g_private_made[1] = false;
}

/* Create (or open the existing) real directory `name` under `dirfd`, never through a link, noting
   whether this call created it */
static int open_real_dir_made(int dirfd, const char *name, bool *made, struct stat *id) {
  bool now = false;
  if (mkdirat(dirfd, name, 0700) == 0) now = true;
  else if (errno != EEXIST) return -1;
  int fd = openat(dirfd, name, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
  if (fd >= 0 && now) {
    *made = fstat(fd, id) == 0;
  }
  return fd;
}

/* Remove the empty directory `name` under `dirfd` only if it is still the one recorded */
static void rmdir_if_same(int dirfd, const char *name, const struct stat *id) {
  struct stat now;
  if (fstatat(dirfd, name, &now, AT_SYMLINK_NOFOLLOW) == 0 && S_ISDIR(now.st_mode) && now.st_dev == id->st_dev &&
      now.st_ino == id->st_ino) {
    (void)unlinkat(dirfd, name, AT_REMOVEDIR);
  }
}

/* TMPDIR is inside the project (with --shared-tmpdir nothing private is made there) */
static bool g_tmp_base_in_project = false;

bool tmt_runner_shared_tmpdir_in_project(const char *abs_proj) {
  if (g_private_tmpdir) return false;
  /* An absolute TMPDIR may have been created or redirected by the baseline build. */
  const char *base = getenv("TMPDIR");
  if (!base || !base[0] || base[0] != '/') return g_tmp_base_in_project;
  char resolved[PATH_MAX];
  size_t len = strlen(abs_proj);
  return realpath(base, resolved) && strncmp(resolved, abs_proj, len) == 0 &&
         (resolved[len] == '/' || resolved[len] == '\0');
}

int tmt_runner_place_private_tmpdirs(const char *abs_proj) {
  close_private();
  const char *base = tmt_runner_tmp_base();
  size_t pl = strlen(abs_proj);
  g_tmp_base_in_project = base[0] && strncmp(base, abs_proj, pl) == 0 && (base[pl] == '/' || base[pl] == '\0');
  if (!g_private_tmpdir || !base[0] || strncmp(base, abs_proj, pl) != 0 || (base[pl] != '/' && base[pl] != '\0')) {
    return 0;
  }
  /* Under a TMPDIR inside the project, another command's live TMPDIR would be copied into the build
     copies, and leaving TMPDIR out of them would drop whatever the project keeps there. They go to
     .tmt-c-work instead, which no copy takes, in a directory of this run's own (another run on the
     same project has its own). */
  int proj = open(abs_proj, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
  if (proj < 0) return -1;
  g_private_dirs_fd[0] = proj;
  /* Another run that ends meanwhile removes the empty directories it made, between our opening
     them and making the run directory in them: open the chain again */
  for (int attempt = 0; attempt < 8 && g_private_parent_fd < 0; attempt++) {
    if (g_private_dirs_fd[1] >= 0) close(g_private_dirs_fd[1]);
    g_private_dirs_fd[1] = open_real_dir_made(proj, ".tmt-c-work", &g_private_made[0], &g_private_made_id[0]);
    if (g_private_dirs_fd[1] < 0) {
      if (errno == ENOENT) continue; /* removed between mkdir and open: again */
      close_private();
      return -1;
    }
    int tmp = open_real_dir_made(g_private_dirs_fd[1], "tmp", &g_private_made[1], &g_private_made_id[1]);
    if (tmp < 0) {
      if (errno == ENOENT) continue; /* .tmt-c-work itself was removed meanwhile */
      close_private();
      return -1;
    }
    for (unsigned k = 0; k < 64 && g_private_parent_fd < 0; k++) {
      uint64_t usec = (uint64_t)(tmt_now_sec() * 1e6);
      unsigned r = (unsigned)getpid() * 2654435761u ^ (unsigned)(usec & 0xffffffffu) ^ (k * 40503u);
      snprintf(g_private_run_name, sizeof(g_private_run_name), "run.%08x", r);
      if (mkdirat(tmp, g_private_run_name, 0700) == 0) {
        g_private_parent_fd = openat(tmp, g_private_run_name, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
        if (g_private_parent_fd < 0) (void)unlinkat(tmp, g_private_run_name, AT_REMOVEDIR);
      } else if (errno != EEXIST) { /* ENOENT: removed meanwhile, try the chain again */
        break;
      }
    }
    close(tmp);
  }
  if (g_private_parent_fd < 0 ||
      snprintf(g_private_parent, sizeof(g_private_parent), "%s/.tmt-c-work/tmp/%s", abs_proj, g_private_run_name) >=
          (int)sizeof(g_private_parent)) {
    close_private();
    return -1;
  }
  return 0;
}

void tmt_runner_unplace_private_tmpdirs(void) {
  if (g_private_parent_fd >= 0 && g_private_dirs_fd[1] >= 0) {
    /* This run's directory, then .tmt-c-work/tmp and .tmt-c-work when nothing else is left in them
       (another run's directory keeps them) */
    int tmp = openat(g_private_dirs_fd[1], "tmp", O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (tmp >= 0) {
      struct stat a, b;
      if (fstat(g_private_parent_fd, &a) == 0 && fstatat(tmp, g_private_run_name, &b, AT_SYMLINK_NOFOLLOW) == 0 &&
          a.st_dev == b.st_dev && a.st_ino == b.st_ino) {
        (void)unlinkat(tmp, g_private_run_name, AT_REMOVEDIR);
      }
      close(tmp);
    }
    /* Only what this run made, and only when empty (another run's directory keeps them) */
    if (g_private_made[1]) rmdir_if_same(g_private_dirs_fd[1], "tmp", &g_private_made_id[1]);
    if (g_private_made[0]) rmdir_if_same(g_private_dirs_fd[0], ".tmt-c-work", &g_private_made_id[0]);
  }
  close_private();
}

bool tmt_runner_private_tmpdir(void) {
  return g_private_tmpdir;
}

static int cmp_name(const void *a, const void *b) {
  return strcmp(*(char *const *)a, *(char *const *)b);
}

/* The sorted names of the entries the user owns in dir (at most 200000), or -1 */
static void free_names(char **names, size_t n);

static int owned_names(const char *dir, char ***out, size_t *count) {
  *out = NULL;
  *count = 0;
  DIR *d = opendir(dir);
  if (!d) return -1;
  int dfd = dirfd(d);
  uid_t me = getuid();
  size_t cap = 0, n = 0;
  char **names = NULL;
  struct dirent *de;
  size_t visited = 0;
  bool ok = true;
  while ((de = readdir(d)) != NULL) {
    if (++visited > 100000) { ok = false; break; } /* too big to compare cheaply */
    if (strcmp(de->d_name, ".") == 0 || strcmp(de->d_name, "..") == 0) continue;
    struct stat st;
    if (fstatat(dfd, de->d_name, &st, AT_SYMLINK_NOFOLLOW) != 0 || st.st_uid != me) continue;
    if (n == cap) {
      size_t ncap = cap ? cap * 2 : 64;
      char **grown = (char **)realloc(names, ncap * sizeof(char *));
      if (!grown) { ok = false; break; }
      names = grown;
      cap = ncap;
    }
    names[n] = strdup(de->d_name);
    if (!names[n]) { ok = false; break; }
    n++;
  }
  closedir(d);
  if (!ok) {
    /* A partial list would make old entries look new */
    free_names(names, n);
    return -1;
  }
  if (n > 1) qsort(names, n, sizeof(char *), cmp_name);
  *out = names;
  *count = n;
  return 0;
}

static void free_names(char **names, size_t n) {
  for (size_t i = 0; i < n; i++) free(names[i]);
  free(names);
}

void tmt_tmp_snapshot_take(tmt_tmp_snapshot snaps[2]) {
  memset(snaps, 0, 2 * sizeof(*snaps));
  const char *dirs[2] = {tmt_runner_tmp_base(), "/tmp"};
  for (int k = 0; k < 2; k++) {
    char real[PATH_MAX];
    if (!realpath(dirs[k], real) || strlen(real) >= sizeof(snaps[k].dir)) continue;
    if (k == 1 && snaps[0].taken && strcmp(real, snaps[0].dir) == 0) continue;
    snprintf(snaps[k].dir, sizeof(snaps[k].dir), "%s", real);
    snaps[k].taken = owned_names(real, &snaps[k].names, &snaps[k].count) == 0;
  }
}

/* The length of the random part ending name after its last '-', '_' or '.' (as mkstemp's XXXXXX or
   Python's mkdtemp make it: 6 to 12 letters, digits or '_', one of them a digit, '_' or capital),
   or 0 when the name has none. The longest such part: a '_' may be in it ("femu-exec-x_ab12cd") */
static size_t random_suffix_len(const char *name) {
  size_t len = strlen(name);
  for (size_t cut = 12; cut >= 6; cut--) {
    if (cut >= len) continue;
    char sep = name[len - cut - 1];
    if (sep != '-' && sep != '.' && sep != '_') continue;
    const char *suf = name + len - cut;
    bool ok = true, marked = false;
    for (size_t i = 0; i < cut && ok; i++) {
      unsigned char c = (unsigned char)suf[i];
      ok = isalnum(c) || c == '_';
      marked = marked || isdigit(c) || c == '_' || isupper(c);
    }
    if (ok && marked) return cut;
  }
  return 0;
}

/* tmtc's own temporary names (a command's tmt.XXXXXX, a run's tmt-c-XXXXXX, tmt-c-outputs-XXXXXX),
   left by another run at the same time or reported on their own when they could not be removed */
static bool own_tmp_name(const char *name) {
  /* The lock of a project's runs (kept: see take_tree_lock in campaign.c) */
  if (strncmp(name, "tmt-c-lock-", 11) == 0) return true;
  static const char *const prefixes[] = { "tmt.", "tmt-c-outputs-", "tmt-c-", "tmt-baseline-" };
  for (size_t i = 0; i < sizeof(prefixes) / sizeof(prefixes[0]); i++) {
    size_t pl = strlen(prefixes[i]);
    if (strncmp(name, prefixes[i], pl) != 0 || strlen(name + pl) != 6) continue;
    bool alnum = true;
    for (const char *p = name + pl; *p && alnum; p++) alnum = isalnum((unsigned char)*p) != 0;
    if (alnum) return true;
  }
  return false;
}

size_t tmt_tmp_snapshot_report(tmt_tmp_snapshot snaps[2], FILE *fp) {
  size_t total = 0;
  for (int k = 0; k < 2; k++) {
    if (!snaps[k].taken) continue;
    char **now = NULL;
    size_t nnow = 0;
    if (owned_names(snaps[k].dir, &now, &nnow) == 0) {
      /* Names that differ only by a random suffix make one group, "femu-exec-* (2)" */
      typedef struct { const char *name; size_t stem; size_t count; } group;
      group *groups = (group *)calloc(nnow ? nnow : 1, sizeof(*groups));
      size_t ngroups = 0, fresh = 0;
      for (size_t i = 0; groups && i < nnow; i++) {
        if (snaps[k].count &&
            bsearch(&now[i], snaps[k].names, snaps[k].count, sizeof(char *), cmp_name)) {
          continue;
        }
        if (own_tmp_name(now[i])) continue;
        fresh++;
        size_t rnd = random_suffix_len(now[i]);
        size_t stem = rnd ? strlen(now[i]) - rnd : strlen(now[i]);
        size_t g = 0;
        while (g < ngroups && !(rnd && groups[g].stem == stem && groups[g].stem < strlen(groups[g].name) &&
                                strncmp(groups[g].name, now[i], stem) == 0)) {
          g++;
        }
        if (g == ngroups) groups[ngroups++] = (group){ now[i], stem, 0 };
        groups[g].count++;
      }
      if (fresh > 0 && fp) {
        char shown[400] = "";
        size_t used = 0;
        for (size_t g = 0; g < ngroups && g < 5 && used + 1 < sizeof(shown); g++) {
          int w = groups[g].count > 1
                      ? snprintf(shown + used, sizeof(shown) - used, "%s%.*s* (%zu)", g ? ", " : "",
                                 (int)groups[g].stem, groups[g].name, groups[g].count)
                      : snprintf(shown + used, sizeof(shown) - used, "%s%s", g ? ", " : "", groups[g].name);
          if (w > 0) used = used + (size_t)w < sizeof(shown) ? used + (size_t)w : sizeof(shown) - 1;
        }
        char clean[400];
        tmt_sanitize_terminal(shown, clean, sizeof(clean));
        fprintf(fp,
                "targeted-mutation-c: note: %zu entr%s appeared in %s during the run and %s still there (%s%s). "
                "Any program running at the same time may have made them, not only this run's builds and tests "
                "(tmtc cannot tell which). If the names are your tests', they create them under a fixed path "
                "instead of $TMPDIR, and a mutant that makes them fail or crash leaves them behind; builds and "
                "tests get a TMPDIR of their own that is removed.\n",
                fresh, fresh == 1 ? "y" : "ies", snaps[k].dir, fresh == 1 ? "is" : "are", clean,
                ngroups > 5 ? ", ..." : "");
      }
      free(groups);
      total += fresh;
      free_names(now, nnow);
    }
    free_names(snaps[k].names, snaps[k].count);
    snaps[k].names = NULL;
    snaps[k].count = 0;
    snaps[k].taken = false;
  }
  return total;
}

/* Commands whose TMPDIR could not be removed whole (something still wrote there after the
   command ended), and the first such directory */
static atomic_uint g_tmp_leftovers;
static char g_tmp_leftover_path[1100];
static pthread_mutex_t g_tmp_leftover_mu = PTHREAD_MUTEX_INITIALIZER;

unsigned tmt_runner_tmp_leftovers(char *first, size_t cap) {
  pthread_mutex_lock(&g_tmp_leftover_mu);
  if (first && cap) snprintf(first, cap, "%s", g_tmp_leftover_path);
  pthread_mutex_unlock(&g_tmp_leftover_mu);
  return atomic_load(&g_tmp_leftovers);
}

/* Remove the entry name of the directory parent and all it holds. Every step goes through a
   descriptor of the directory checked before it, so a directory swapped for a link meanwhile is
   never followed; a directory of another file system (a mount point) is left alone. Returns
   whether the entry is gone. */
#ifdef __linux__
#ifndef O_PATH
#define O_PATH 010000000
#endif
/* The mount a descriptor lies on (-1: unknown). A bind mount shares its device number with the
   file system it is mounted on, so st_dev alone does not show the boundary. */
static long mount_id(int fd) {
  char path[64];
  snprintf(path, sizeof(path), "/proc/self/fdinfo/%d", fd);
  int fd2 = open(path, O_RDONLY | O_CLOEXEC); /* a command started meanwhile must not inherit it */
  if (fd2 < 0) return -1;
  FILE *f = fdopen(fd2, "r");
  if (!f) {
    close(fd2);
    return -1;
  }
  char line[256];
  long id = -1;
  while (fgets(line, sizeof(line), f)) {
    if (sscanf(line, "mnt_id: %ld", &id) == 1) break;
  }
  fclose(f);
  return id;
}
#endif

/* Make a directory the test cannot list (mode 000) listable, changing the mode of no other entry
   that took its name since it was checked */
static bool make_listable(int parent, const char *name, const struct stat *st, long mnt) {
#ifdef __linux__
  /* By descriptor, once it is known to be the directory checked and on the same mount (a bind
     mount is not ours to change): a path-only descriptor needs no permission on the directory */
  int pfd = openat(parent, name, O_PATH | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
  if (pfd < 0) return false;
  struct stat pst;
  bool ours = mnt >= 0 && fstat(pfd, &pst) == 0 && pst.st_dev == st->st_dev && pst.st_ino == st->st_ino &&
              mount_id(pfd) == mnt;
  char proc[64];
  snprintf(proc, sizeof(proc), "/proc/self/fd/%d", pfd);
  bool ok = ours && chmod(proc, 0700) == 0;
  close(pfd);
  return ok;
#else
  /* By name (macOS has no path-only descriptor and no bind mounts); the identity is checked again
     on open */
  (void)st;
  (void)mnt;
  return fchmodat(parent, name, 0700, AT_SYMLINK_NOFOLLOW) == 0;
#endif
}

/* Remove `name` under `parent` with all it holds. `want` (the top directory only): the directory it
   must be, checked on the opened descriptor before anything in it is removed. */
static bool remove_entry(int parent, const char *name, dev_t dev, long mnt, int depth, const struct stat *want) {
  struct stat st;
  if (fstatat(parent, name, &st, AT_SYMLINK_NOFOLLOW) != 0) return errno == ENOENT;
  if (!S_ISDIR(st.st_mode)) return !want && (unlinkat(parent, name, 0) == 0 || errno == ENOENT);
  if (st.st_dev != dev || depth > 512) return false;
  if (want && (st.st_dev != want->st_dev || st.st_ino != want->st_ino)) return false;
  if (unlinkat(parent, name, AT_REMOVEDIR) == 0) return true;
  int fd = openat(parent, name, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
  if (fd < 0 && errno == EACCES) {
    /* A test may leave a directory it cannot list */
    if (!make_listable(parent, name, &st, mnt)) return false;
    fd = openat(parent, name, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
  }
  if (fd < 0) return false;
  struct stat fst;
  if (fstat(fd, &fst) != 0 || fst.st_dev != dev || fst.st_ino != st.st_ino ||
      (want && (fst.st_dev != want->st_dev || fst.st_ino != want->st_ino))) {
    close(fd); /* replaced since it was checked: what is opened is emptied, and it is not ours */
    return false;
  }
#ifdef __linux__
  if (mnt < 0 || mount_id(fd) != mnt) {
    /* a mount (a bind mount keeps the device number), or no way to tell: not ours to empty */
    close(fd);
    return false;
  }
#else
  (void)mnt;
#endif
  if ((fst.st_mode & 0700) != 0700) fchmod(fd, fst.st_mode | 0700);
  DIR *d = fdopendir(fd);
  if (!d) {
    close(fd);
    return false;
  }
  bool all = true;
  /* Names first, then removal: removing while reading a directory may skip entries. The second
     pass retries what the first could not remove (an entry gone by then is no failure). */
  for (int pass = 0; pass < 2; pass++) {
    all = true;
    rewinddir(d);
    char **names = NULL;
    size_t n = 0, cap = 0;
    struct dirent *de;
    while ((de = readdir(d)) != NULL) {
      if (strcmp(de->d_name, ".") == 0 || strcmp(de->d_name, "..") == 0) continue;
      if (n == cap) {
        size_t ncap = cap ? cap * 2 : 32;
        char **grown = (char **)realloc(names, ncap * sizeof(char *));
        if (!grown) break;
        names = grown;
        cap = ncap;
      }
      if ((names[n] = strdup(de->d_name)) != NULL) n++;
    }
    for (size_t k = 0; k < n; k++) {
      if (!remove_entry(dirfd(d), names[k], dev, mnt, depth + 1, NULL)) all = false;
      free(names[k]);
    }
    free(names);
    if (n == 0) break;
  }
  closedir(d);
  return all && (unlinkat(parent, name, AT_REMOVEDIR) == 0 || errno == ENOENT);
}

/* Remove a command's TMPDIR, only if `dir` still names the directory made for it (`id`) */
static void remove_private_tmpdir(const char *dir, const struct stat *id) {
  const char *slash = strrchr(dir, '/');
  if (!slash) return;
  char parent[1100];
  snprintf(parent, sizeof(parent), "%.*s", (int)(slash - dir), dir);
  bool held = g_private_parent_fd >= 0 && strcmp(parent, g_private_parent) == 0;
  /* Through the held descriptor only: the path may name another directory by now */
  int pfd = held ? fcntl(g_private_parent_fd, F_DUPFD_CLOEXEC, 0)
                 : open(parent[0] ? parent : "/", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
  /* A base the user may search and write but not list (mode 0300) */
#if defined(__linux__)
  if (pfd < 0 && !held) pfd = open(parent[0] ? parent : "/", O_PATH | O_DIRECTORY | O_CLOEXEC);
#elif defined(O_SEARCH)
  if (pfd < 0 && !held) pfd = open(parent[0] ? parent : "/", O_SEARCH | O_DIRECTORY | O_CLOEXEC);
#endif
  struct stat st;
  bool gone = false;
  if (pfd >= 0) {
    long mnt = -1;
#ifdef __linux__
    mnt = mount_id(pfd);
#endif
    gone = true;
    if (fstatat(pfd, slash + 1, &st, AT_SYMLINK_NOFOLLOW) == 0) {
      /* Another directory in its place (the command moved its own away): not ours to remove */
      gone = S_ISDIR(st.st_mode) && st.st_dev == id->st_dev && st.st_ino == id->st_ino &&
             remove_entry(pfd, slash + 1, st.st_dev, mnt, 0, id);
    } else if (errno != ENOENT) {
      gone = false;
    }
    close(pfd);
  }
  if (!gone && atomic_fetch_add(&g_tmp_leftovers, 1) == 0) {
    pthread_mutex_lock(&g_tmp_leftover_mu);
    snprintf(g_tmp_leftover_path, sizeof(g_tmp_leftover_path), "%s", dir);
    pthread_mutex_unlock(&g_tmp_leftover_mu);
  }
}

/* Remove a directory tree without crossing mount boundaries or following symlinks. Whether it is all
   gone: a mount in it (or dir being one) is left with the directories that lead to it. */
bool tmt_runner_rm_rf_safe(const char *dir) {
  if (!dir || !dir[0]) return true;
  char clean[PATH_MAX];
  size_t len = strlen(dir);
  while (len > 1 && dir[len - 1] == '/') len--;
  if (len == 0 || len >= sizeof(clean)) return false;
  memcpy(clean, dir, len);
  clean[len] = '\0';
  if (strcmp(clean, "/") == 0) return false;

  const char *slash = strrchr(clean, '/');
  char parent[PATH_MAX];
  const char *leaf = clean;
  if (!slash) {
    snprintf(parent, sizeof(parent), ".");
  } else if (slash == clean) {
    snprintf(parent, sizeof(parent), "/");
    leaf = slash + 1;
  } else {
    size_t plen = (size_t)(slash - clean);
    memcpy(parent, clean, plen);
    parent[plen] = '\0';
    leaf = slash + 1;
  }
  if (!leaf[0] || strcmp(leaf, ".") == 0 || strcmp(leaf, "..") == 0) return false;

  int pfd = open(parent, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
#if defined(__linux__)
  if (pfd < 0) pfd = open(parent, O_PATH | O_DIRECTORY | O_CLOEXEC);
#elif defined(O_SEARCH)
  if (pfd < 0) pfd = open(parent, O_SEARCH | O_DIRECTORY | O_CLOEXEC);
#endif
  if (pfd < 0) return errno == ENOENT;

  long mnt = -1;
#ifdef __linux__
  mnt = mount_id(pfd);
#endif
  /* The file system is the parent's, not the entry's own: dir may be a mount point itself */
  struct stat st, pst;
  bool ok = fstat(pfd, &pst) == 0;
  if (!ok) {
    /* nothing is known about where it lies: left alone */
  } else if (fstatat(pfd, leaf, &st, AT_SYMLINK_NOFOLLOW) == 0) {
    if (S_ISDIR(st.st_mode)) {
      ok = remove_entry(pfd, leaf, pst.st_dev, mnt, 0, NULL);
    } else {
      ok = unlinkat(pfd, leaf, 0) == 0 || errno == ENOENT;
    }
  } else if (errno != ENOENT) {
    ok = false;
  }
  close(pfd);
  return ok;
}

static pthread_mutex_t g_spawn_mu = PTHREAD_MUTEX_INITIALIZER;

/* Every fork of tmtc's worker threads holds this from creating its descriptors to forking, so no
   child inherits another's pipe before it is marked close-on-exec */
void tmt_runner_spawn_lock(void) {
  pthread_mutex_lock(&g_spawn_mu);
}

void tmt_runner_spawn_unlock(void) {
  pthread_mutex_unlock(&g_spawn_mu);
}

static void sig_handler(int sig) {
  g_interrupted_sig = sig;
}

/* The signals that stop a run: tmtc stops what it started and cleans up. SIGHUP comes when the
   terminal closes */
static const int k_stop_signals[] = { SIGINT, SIGTERM, SIGHUP, SIGQUIT };
#define STOP_SIGNAL_COUNT (sizeof(k_stop_signals) / sizeof(k_stop_signals[0]))

void tmt_runner_install_signal_handlers(void) {
  struct sigaction sa;
  memset(&sa, 0, sizeof(sa));
  sa.sa_handler = sig_handler;
  sigemptyset(&sa.sa_mask);
  sa.sa_flags = 0; /* no SA_RESTART so wait/poll wakes cleanly */
  for (size_t i = 0; i < STOP_SIGNAL_COUNT; i++) {
    int sig = k_stop_signals[i];
    struct sigaction was;
    /* One started with SIGHUP or SIGQUIT ignored (nohup, a shell's background job) goes on */
    if ((sig == SIGHUP || sig == SIGQUIT) && sigaction(sig, NULL, &was) == 0 && was.sa_handler == SIG_IGN) continue;
    sigaction(sig, &sa, NULL);
  }
  signal(SIGCHLD, SIG_DFL);
  signal(SIGPIPE, SIG_IGN);
}

bool tmt_runner_interrupted(uint32_t *out_code) {
  int sig = (int)g_interrupted_sig;
  if (sig == 0) return false;
  if (out_code) *out_code = 128u + (uint32_t)sig;
  return true;
}

extern char **environ;

/* Build child envp array in parent (async-signal-safe: no setenv after fork in multithreaded process) */
static char **build_child_envp(const char *const *extra_env) {
  size_t base_n = 0;
  if (environ) while (environ[base_n]) base_n++;
  size_t extra_n = 0;
  if (extra_env) while (extra_env[extra_n]) extra_n++;

  /* A build is told which compiler to use; everything else tmtc runs is a test or a check */
  bool is_build = false;
  for (size_t j = 0; j < extra_n; j++) is_build |= strncmp(extra_env[j], "CC=", 3) == 0;

  char **envp = (char **)calloc(base_n + extra_n + 1, sizeof(char *));
  if (!envp) return NULL;
  size_t out_n = 0;

  for (size_t i = 0; i < base_n; i++) {
    /* Nested campaigns must start with clean baselines and controls. */
    if (strncmp(environ[i], "TMT_MUTANT_FN=", 14) == 0 ||
        strncmp(environ[i], "TMT_MUTANT_FILE=", 16) == 0 ||
        strncmp(environ[i], "TMT_MUTANT_LINE=", 16) == 0 ||
        strncmp(environ[i], "TMT_MUTANT_ID=", 14) == 0) continue;
    /* What a campaign whose test runs this tmtc told its own probes: a program of this campaign that
       got it would run as a replay of a mutant it does not have, and leave no observation. A build
       keeps it: the compiler wrapper it starts may be the program the outer campaign tests, and a
       program of this campaign has another build ID, so it computes the original there. */
    if (!is_build && (strncmp(environ[i], "TMT_C_MUTANT=", 13) == 0 ||
                      strncmp(environ[i], "TMT_C_TRACE_DIR=", 16) == 0)) continue;
    const char *eq = strchr(environ[i], '=');
    size_t klen = eq ? (size_t)(eq - environ[i]) : strlen(environ[i]);
    bool overridden = false;
    for (size_t j = 0; j < extra_n; j++) {
      if (strncmp(environ[i], extra_env[j], klen) == 0 && extra_env[j][klen] == '=') {
        overridden = true;
        break;
      }
    }
    if (!overridden) envp[out_n++] = environ[i];
  }
  for (size_t j = 0; j < extra_n; j++) {
    envp[out_n++] = (char *)extra_env[j];
  }
  envp[out_n] = NULL;
  return envp;
}

/* Sticky streaming scan for "[TMT_RT_ERR]" across chunk boundaries so later stderr cannot evict it */
static void scan_stderr_rt_err(const char *buf, size_t n, size_t *pos, bool *saw) {
  static const char pat[] = "[TMT_RT_ERR]";
  const size_t plen = sizeof(pat) - 1;
  if (*saw) return;
  size_t p = *pos;
  for (size_t i = 0; i < n; i++) {
    if (buf[i] == pat[p]) {
      p++;
      if (p == plen) { *saw = true; *pos = 0; return; }
    } else {
      p = (buf[i] == pat[0]) ? 1 : 0;
    }
  }
  *pos = p;
}

/* Whether text says a process was stopped by a signal: make's "*** [target] Killed" (GNU) /
   "Killed: 9" (BSD) / "Error 137", the drivers' "Killed signal terminated program cc1" (GCC) and
   "failed due to signal" / "unable to execute command: Killed" (Clang), a shell's "Terminated" or
   "Segmentation fault" for a recipe line. Source rebuilds run with English messages (LC_MESSAGES=C)
   so that these are what is printed */
static bool says_stopped_by_signal(const char *text) {
  static const char *const k_marks[] = { "] Killed", "Killed: ", "Killed signal", "due to signal",
                                         "] Terminated", "Terminated: ", "Segmentation fault", "Error 139", "Error 134", "] Aborted", "Abort trap",
                                         "Bus error", "Illegal instruction", "Error 137", "Error 143",
                                         "terminated by signal", "execute command: Killed" };
  for (size_t i = 0; i < sizeof(k_marks) / sizeof(k_marks[0]); i++) {
    if (strstr(text, k_marks[i])) return true;
  }
  return false;
}

/* Sticky streaming scan for the signal messages across chunk boundaries: the last bytes of the
   previous chunk are kept in carry (shorter than the longest mark) */
static void scan_build_messages(const char *buf, size_t n, char *carry, size_t *carry_len, tmt_proc_result *out) {
  enum { KEEP = 63, STEP = 512 };
  static const char *const failures[] = {
    "] Killed", "Killed: 9", "Error 137", "Killed signal", "execute command: Killed",
    "Too many open files", "Resource temporarily unavailable", "Cannot allocate memory",
    "No space left on device", "Rename failed: No such file or directory"
  };
  if (out->saw_signal_msg && out->resource_error) return;
  char joined[KEEP + STEP + 1];
  for (size_t off = 0; off < n; off += STEP) {
    size_t c = n - off < STEP ? n - off : STEP;
    memcpy(joined, carry, *carry_len);
    memcpy(joined + *carry_len, buf + off, c);
    size_t jl = *carry_len + c;
    joined[jl] = '\0';
    for (size_t i = 0; i < jl; i++) {
      if (joined[i] == '\0') joined[i] = ' '; /* a NUL in the output would end what strstr reads */
    }
    for (size_t i = 0; !out->resource_error && i < sizeof(failures) / sizeof(failures[0]); i++) {
      if (strstr(joined, failures[i])) out->resource_error = failures[i];
    }
    if (!out->saw_signal_msg && says_stopped_by_signal(joined)) out->saw_signal_msg = true;
    size_t keep = jl < KEEP ? jl : KEEP;
    memmove(carry, joined + jl - keep, keep);
    *carry_len = keep;
  }
}


/* Set while a source rebuild runs (tmt_runner_exec_build): its stdout is read for the signal
   messages */
static __thread bool t_capture_stdout = false;
static __thread tmt_compile_list *t_compiles;
static __thread const char *t_target;

/* Best effort for make's echoed compile commands. Retain no command text. */
static void collect_compile(char *line) {
  if (!t_compiles || t_compiles->count >= 32) return;
  bool compile = false;
  const char *source = NULL;
  char *save = NULL;
  for (char *tok = strtok_r(line, " \t\r", &save); tok; tok = strtok_r(NULL, " \t\r", &save)) {
    if (!strcmp(tok, "-c")) compile = true;
    if (tok[0] == '-') continue;
    const char *ext = strrchr(tok, '.');
    if (ext && (!strcmp(ext, ".c") || !strcmp(ext, ".cc") || !strcmp(ext, ".cpp") || !strcmp(ext, ".cxx")))
      source = tok;
  }
  if (!compile || !source || !t_target) return;
  while (!strncmp(source, "./", 2)) source += 2;
  size_t n = strlen(source), m = strlen(t_target);
  if (!strcmp(source, t_target) || (n > m && source[n-m-1] == '/' && !strcmp(source+n-m, t_target))) return;
  uint64_t hash = tmt_fnv1a64(source, n);
  for (size_t i = 0; i < t_compiles->count; i++) if (t_compiles->hashes[i] == hash) return;
  tmt_sanitize_terminal(source, t_compiles->sources[t_compiles->count], sizeof(t_compiles->sources[0]));
  t_compiles->hashes[t_compiles->count++] = hash;
}

/* A file for a child's output, already removed: nothing is left behind (-1 when none). Under a
   TMPDIR inside the project it goes to this run's directory in .tmt-c-work, which no build copy
   takes (a copy made meanwhile would meet the name and lose the file) */
static int open_scratch_file(void) {
  if (g_private_parent_fd >= 0) {
    for (unsigned k = 0; k < 64; k++) {
      char name[64];
      unsigned r = (unsigned)getpid() * 2654435761u ^ (unsigned)((uint64_t)(tmt_now_sec() * 1e6) & 0xffffffffu) ^
                   (k * 40503u) ^ (unsigned)(uintptr_t)&name;
      snprintf(name, sizeof(name), "out.%08x", r);
      int fd = openat(g_private_parent_fd, name, O_RDWR | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
      if (fd >= 0) {
        (void)unlinkat(g_private_parent_fd, name, 0);
        return fd;
      }
      if (errno != EEXIST) break;
    }
  }
  const char *dir = tmt_runner_tmp_base();
  if (!dir || !dir[0] || g_tmp_base_in_project) dir = "/tmp"; /* never in the tree the copies take */
  char path[PATH_MAX];
  int n = snprintf(path, sizeof(path), "%s/tmt-c-out-XXXXXX", dir);
  if (n <= 0 || (size_t)n >= sizeof(path)) return -1;
  int fd = mkstemp(path);
  if (fd < 0) return -1;
  unlink(path);
  fcntl(fd, F_SETFD, FD_CLOEXEC);
  return fd;
}

static void capture_chunk(tmt_output_capture *log, tmt_log_stream *stream, const char *buf, size_t len) {
  if (log->full) {
    size_t take = len < sizeof(stream->tail) ? len : sizeof(stream->tail);
    size_t keep = sizeof(stream->tail) - take;
    if (keep > stream->tail_len) keep = stream->tail_len;
    memmove(stream->tail, stream->tail + stream->tail_len - keep, keep);
    memcpy(stream->tail + keep, buf + len - take, take);
    stream->tail_len = keep + take;
  }
  if (log->failed || stream->truncated) return;
  size_t n = tmt_log_append_chunk(stream->written, len, log->full ? 32u * 1024u * 1024u : TMT_LOG_LIMIT);
  if (n && fwrite(buf, 1, n, stream->file) != n) log->failed = true;
  stream->written += n;
  stream->truncated = n < len;
}

typedef struct {
  char carry[64], line[8192];
  size_t carry_len, used;
} build_stdout_scan;

static void scan_build_stdout(build_stdout_scan *scan, const char *buf, size_t n, tmt_proc_result *out) {
  if (t_compiles && t_compiles->count < 32) {
    for (size_t i = 0; i < n; i++) {
      if (buf[i] == '\n') {
        if (scan->used < sizeof(scan->line)) {
          scan->line[scan->used] = 0;
          collect_compile(scan->line);
        }
        scan->used = 0;
      } else if (scan->used < sizeof(scan->line)) scan->line[scan->used++] = buf[i];
    }
  }
  scan_build_messages(buf, n, scan->carry, &scan->carry_len, out);
}

/* Reads what a child wrote to fd (up to 64 MiB) for the signal messages */
static void scan_file_for_signals(int fd, tmt_proc_result *out) {
  /* A surviving fixture shares the file offset. */
  build_stdout_scan scan = {0};
  char buf[4096];
  for (size_t total = 0; total < (64u << 20) && !out->saw_signal_msg;) {
    ssize_t r = pread(fd, buf, sizeof(buf), (off_t)total);
    if (r < 0 && errno == EINTR) continue;
    if (r <= 0) break;
    scan_build_stdout(&scan, buf, (size_t)r, out);
    total += (size_t)r;
  }
}

/* Bound each turn so a continuous writer cannot starve timeouts or stderr. */
static void drain_log_stdout(int *fd, int chunks, tmt_output_capture *log, build_stdout_scan *scan,
                             tmt_proc_result *out) {
  for (int i = 0; i < chunks; i++) {
    char buf[4096];
    ssize_t n = read(*fd, buf, sizeof(buf));
    if (n > 0) {
      if (log) capture_chunk(log, &log->out, buf, (size_t)n);
      if (scan && t_capture_stdout) scan_build_stdout(scan, buf, (size_t)n, out);
      continue;
    }
    if (n < 0 && errno == EINTR) continue;
    if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) return;
    if (n < 0 && log) log->failed = true;
    close(*fd);
    *fd = -1;
    return;
  }
}

static int runner_exec(tmt_setup_progress *phase, const char *cmd, const char *cwd, const char *const *extra_env, double timeout_sec,
                       double kill_grace_sec, bool network_none, tmt_proc_result *out, double t0);

int tmt_runner_exec_build(tmt_setup_progress *phase, tmt_compile_list *list, const char *target,
                          const char *cmd, const char *cwd, const char *const *extra_env, double timeout_sec,
                          double kill_grace_sec, bool network_none, tmt_proc_result *out) {
  t_capture_stdout = true;
  t_compiles = list;
  t_target = target;
  int rc = tmt_runner_exec_setup(phase, cmd, cwd, extra_env, timeout_sec, kill_grace_sec, network_none, out);
  t_compiles = NULL;
  t_target = NULL;
  t_capture_stdout = false;
  return rc;
}

/* What the child writes to say which step failed: errno, negative for chdir, with this added for
   --network none or stdout redirection */
#define LAUNCH_NETWORK 0x10000
#define LAUNCH_STDOUT 0x20000
#define LAUNCH_GROUP 0x30000

#ifdef __APPLE__
/* Outbound traffic to the loopback addresses only. A program may also connect to UNIX sockets where
   its own are: in the directory it runs in and those for temporary files. Not to all of them: over
   /var/run/mDNSResponder names would still be looked up outside, and other daemons (Docker, the SSH
   agent launchd keeps in /tmp) act on the network for whoever connects. */
static const char k_loopback_profile[] =
  "(version 1)(allow default)(deny network-outbound)"
  "(allow network-outbound (remote ip \"localhost:*\")"
  " (remote unix-socket (subpath (param \"RUN_DIR\")))"
  " (remote unix-socket (subpath (param \"RUN_TMPDIR\")))"
  " (remote unix-socket (subpath \"/private/tmp\"))"
  " (remote unix-socket (subpath \"/private/var/tmp\"))"
  " (remote unix-socket (subpath \"/private/var/folders\")))"
  "(deny network-outbound (remote unix-socket (regex #\"^/private/tmp/com[.]apple[.]launchd[.]\")))";

/* "<name>=<path resolved>" for sandbox-exec -D, which compares resolved paths; a directory no socket
   is in when the path does not resolve */
static void sandbox_param(char *out, size_t cap, const char *name, const char *path) {
  char real[PATH_MAX];
  if (!path || !path[0] || !realpath(path, real) || snprintf(out, cap, "%s=%s", name, real) >= (int)cap) {
    snprintf(out, cap, "%s=/private/tmp", name);
  }
}
#endif

#ifdef __linux__
/* Of the kernel's interface; <sched.h> has them only with _GNU_SOURCE */
#ifndef CLONE_NEWUSER
#define CLONE_NEWUSER 0x10000000
#endif
#ifndef CLONE_NEWNET
#define CLONE_NEWNET 0x40000000
#endif

static bool write_proc(const char *path, const char *text) {
  int fd = open(path, O_WRONLY | O_CLOEXEC);
  if (fd < 0) return false;
  ssize_t n = write(fd, text, strlen(text));
  int why = errno;
  close(fd);
  errno = why;
  return n == (ssize_t)strlen(text);
}

/* Moves the calling process (a child before its exec, so with one thread) into a network of its own
   that has a loopback interface and nothing else. It keeps its user and group: one that became root
   would pass tests of permissions it fails outside. uid_map, gid_map: "<id> <id> 1". Only
   async-signal-safe calls. False with errno set when the system does not allow it. */
static bool enter_loopback_network(const char *uid_map, const char *gid_map) {
  if (syscall(SYS_unshare, CLONE_NEWUSER | CLONE_NEWNET) != 0) return false;
  int s = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
  if (s < 0) return false;
  struct ifreq lo;
  memset(&lo, 0, sizeof(lo));
  memcpy(lo.ifr_name, "lo", 3);
  lo.ifr_flags = IFF_UP | IFF_LOOPBACK | IFF_RUNNING;
  bool up = ioctl(s, SIOCSIFFLAGS, &lo) == 0;
  int why = errno;
  close(s);
  errno = why;
  if (!up) return false;
  /* A kernel before 3.19 has no setgroups file and does not ask for it */
  if (!write_proc("/proc/self/setgroups", "deny") && errno != ENOENT) return false;
  return write_proc("/proc/self/uid_map", uid_map) && write_proc("/proc/self/gid_map", gid_map);
}
#endif

static void child_launch_failure(int fd, int error, int code) {
  while (write(fd, &error, sizeof(error)) < 0 && errno == EINTR) {}
  _exit(code);
}

void tmt_process_failure(char detail[256], const char *where, const tmt_proc_result *r) {
  snprintf(detail, 256, "%s during %s (%s, errno=%d: %s)",
           r->failure_step && strcmp(r->failure_step, "wait") == 0 ? "wait failure" : "spawn failure",
           where, r->failure_step ? r->failure_step : "unknown", r->failure_errno, strerror(r->failure_errno));
}

void tmt_append_trial_stderr(char detail[256], const tmt_proc_result *r) {
  tmt_append_labeled_stderr(detail, r, "");
}

void tmt_append_labeled_stderr(char detail[256], const tmt_proc_result *r, const char *label) {
  char clean[sizeof(r->stderr_tail)];
  tmt_sanitize_terminal(r->stderr_tail, clean, sizeof(clean));
  size_t used = strlen(detail), n = strlen(clean);
  while (n && clean[n-1] == ' ') clean[--n] = 0;
  size_t prefix = strlen(label) + sizeof("; stderr=") - 1;
  if (!n || used + prefix >= 255) return;
  size_t room = 255 - used - prefix;
  size_t from = n > room ? n - room : 0;
  while (from < n && ((unsigned char)clean[from] & 0xc0) == 0x80) from++;
  snprintf(detail + used, 256 - used, "; %sstderr=%s", label, clean + from);
}

int tmt_runner_exec(const tmt_mutant *mutant, const char *cmd, const char *cwd, const char *const *extra_env,
                    double timeout_sec, double kill_grace_sec, bool network_none,
                    tmt_proc_result *out) {
  /* Stack storage belongs to this trial, including parallel rechecks. */
  char fn[sizeof(mutant->enclosing_fn) + sizeof("TMT_MUTANT_FN=")];
  char file[sizeof(mutant->file) + sizeof("TMT_MUTANT_FILE=")];
  char line[32], id[sizeof(mutant->id) + sizeof("TMT_MUTANT_ID=")];
  const char *env[64];
  if (mutant) {
    snprintf(fn, sizeof(fn), "TMT_MUTANT_FN=%s", mutant->enclosing_fn);
    snprintf(file, sizeof(file), "TMT_MUTANT_FILE=%s", mutant->file);
    snprintf(line, sizeof(line), "TMT_MUTANT_LINE=%u", mutant->line);
    snprintf(id, sizeof(id), "TMT_MUTANT_ID=%s", mutant->id);
    size_t n = 0;
    env[n++] = fn;
    env[n++] = file;
    env[n++] = line;
    env[n++] = id;
    for (size_t i = 0; extra_env && extra_env[i]; i++) {
      if (n == sizeof(env) / sizeof(env[0]) - 1) {
        memset(out, 0, sizeof(*out));
        out->spawn_failed = true;
        return -1;
      }
      env[n++] = extra_env[i];
    }
    env[n] = NULL;
    extra_env = env;
  }
  return tmt_runner_exec_setup(NULL, cmd, cwd, extra_env, timeout_sec, kill_grace_sec, network_none, out);
}

tmt_setup_progress tmt_setup_start(const tmt_config *cfg, const char *name, size_t total) {
  double now = tmt_now_sec();
  double interval = cfg->quiet ? 0 : tmt_progress_resolve_interval_sec(getenv("TMT_PROGRESS_INTERVAL_SEC"), cfg->progress);
  return (tmt_setup_progress){name, 0, total, now, now, interval, NULL, false};
}

/* Keep both streams outside the disposable copy. Only publish a complete file. */
static void finish_failure_log(tmt_output_capture *log, tmt_proc_result *result) {
  if ((result->exit_code || result->timed_out || result->spawn_failed) && !tmt_runner_interrupted(NULL)) {
    char path[] = "/tmp/tmt-baseline-XXXXXX";
    int fd = log->failed ? -1 : mkstemp(path);
    FILE *file = fd >= 0 ? fdopen(fd, "wb") : NULL;
    if (!file && fd >= 0) close(fd);
    bool ok = file != NULL;
    tmt_log_stream *streams[] = {&log->out, &log->err};
    char tail[2][401] = {{0}};
    for (int i = 0; i < 2; i++) {
      tmt_log_stream *stream = streams[i];
      char buf[16384];
      memcpy(buf, stream->tail, stream->tail_len);
      buf[stream->tail_len] = 0;
      const char *start = buf;
      while (((unsigned char)*start & 0xc0) == 0x80) start++;
      tmt_sanitize_terminal(start, tail[i], sizeof(tail[i]));
      if (!ok) continue;
      FILE *src = stream->file;
      ok = !fseek(src, 0, SEEK_SET) && fprintf(file, "\n--- %s ---\n", i ? "stderr" : "stdout") >= 0;
      size_t n;
      while (ok && (n = fread(buf, 1, sizeof(buf), src))) ok = fwrite(buf, 1, n, file) == n;
      if (ferror(src)) ok = false;
      if (ok && stream->truncated)
        ok = fputs("\n--- truncated after 32 MiB; last 400 bytes follow ---\n", file) >= 0 &&
             fwrite(stream->tail, 1, stream->tail_len, file) == stream->tail_len;
    }
    if (!tail[1][0] && result->stderr_tail[0]) {
      size_t len = strlen(result->stderr_tail);
      tmt_sanitize_terminal(result->stderr_tail + (len > 400 ? len - 400 : 0), tail[1], sizeof(tail[1]));
    }
    if (file && fclose(file)) ok = false;
    if (!ok && fd >= 0) unlink(path);
    snprintf(result->failure_log, sizeof(result->failure_log), "log: %s Last output: %s%s%s",
             ok ? path : "unavailable", tail[0], tail[0][0] && tail[1][0] ? " / " : "", tail[1]);
  }
  if (log->out.file) fclose(log->out.file);
  if (log->err.file) fclose(log->err.file);
}

int tmt_runner_exec_setup(tmt_setup_progress *phase, const char *cmd, const char *cwd,
                          const char *const *extra_env, double timeout_sec, double kill_grace_sec,
                          bool network_none, tmt_proc_result *out) {
  memset(out, 0, sizeof(*out));
  double t0 = tmt_now_sec();

  /* A TMPDIR of its own, unless the caller sets one: what a failed or killed test leaves there
     goes with it */
  char tmpdir[1100] = "";
  struct stat tmp_id; /* the directory made for this command */
  memset(&tmp_id, 0, sizeof(tmp_id));
  char tmpdir_env[1120] = "";
  const char *with_tmp[64];
  const char *const *env = extra_env;
  bool caller_tmp = false;
  size_t nextra = 0;
  for (; extra_env && extra_env[nextra]; nextra++) caller_tmp |= strncmp(extra_env[nextra], "TMPDIR=", 7) == 0;
  if (g_private_tmpdir && !caller_tmp && private_parent()[0] &&
      nextra + 2 <= sizeof(with_tmp) / sizeof(with_tmp[0])) {
    bool made;
    if (g_private_parent_fd >= 0) {
      memset(&tmp_id, 0, sizeof(tmp_id));
      /* In this run's own directory, by descriptor */
      made = false;
      for (int k = 0; k < 64 && !made; k++) {
        char name[32];
        snprintf(name, sizeof(name), "tmt.%u", atomic_fetch_add(&g_private_seq, 1));
        made = mkdirat(g_private_parent_fd, name, 0700) == 0;
        if (made) {
          /* The command gets a path: it must still lead to the directory made (the run directory
             may have been moved meanwhile) */
          snprintf(tmpdir, sizeof(tmpdir), "%s/%s", g_private_parent, name);
          struct stat by_path;
          if (fstatat(g_private_parent_fd, name, &tmp_id, AT_SYMLINK_NOFOLLOW) != 0 || !S_ISDIR(tmp_id.st_mode) ||
              lstat(tmpdir, &by_path) != 0 || !S_ISDIR(by_path.st_mode) || tmp_id.st_dev != by_path.st_dev ||
              tmp_id.st_ino != by_path.st_ino) {
            (void)unlinkat(g_private_parent_fd, name, AT_REMOVEDIR);
            made = false;
            break;
          }
        } else if (errno != EEXIST) {
          break;
        }
      }
    } else {
      snprintf(tmpdir, sizeof(tmpdir), "%s/tmt.XXXXXX", private_parent());
      made = mkdtemp(tmpdir) != NULL && lstat(tmpdir, &tmp_id) == 0 && S_ISDIR(tmp_id.st_mode);
    }
    if (made) {
      snprintf(tmpdir_env, sizeof(tmpdir_env), "TMPDIR=%s", tmpdir);
      for (size_t k = 0; k < nextra; k++) with_tmp[k] = extra_env[k];
      with_tmp[nextra] = tmpdir_env;
      with_tmp[nextra + 1] = NULL;
      env = with_tmp;
    } else {
      tmpdir[0] = '\0'; /* run with the inherited one */
    }
  } else if (!g_private_tmpdir && !caller_tmp && tmt_runner_tmp_base()[0] && g_tmp_relative &&
             nextra + 2 <= sizeof(with_tmp) / sizeof(with_tmp[0])) {
    /* The inherited TMPDIR, made absolute: commands run in other directories than tmtc */
    snprintf(tmpdir_env, sizeof(tmpdir_env), "TMPDIR=%s", tmt_runner_tmp_base());
    for (size_t k = 0; k < nextra; k++) with_tmp[k] = extra_env[k];
    with_tmp[nextra] = tmpdir_env;
    with_tmp[nextra + 1] = NULL;
    env = with_tmp;
  }
  tmt_output_capture *log = phase ? phase->capture : NULL;
  tmt_output_capture automatic = {0};
  if (phase && phase->failure_log) phase->capture = log = &automatic;
  if (log) {
    /* The test replaces the successful build. Keep only the last command. */
    if (log->out.file) fclose(log->out.file);
    if (log->err.file) fclose(log->err.file);
    *log = (tmt_output_capture){.phase = phase->name, .command = cmd, .full = phase->failure_log};
    tmt_log_stream *streams[] = {&log->out, &log->err};
    for (size_t i = 0; i < 2; i++) {
      int fd = open_scratch_file();
      if (fd < 0 || !(streams[i]->file = fdopen(fd, "w+b"))) {
        if (fd >= 0) close(fd);
        log->failed = true;
        break;
      }
    }
  }
  int rc = runner_exec(phase, cmd, cwd, env, timeout_sec, kill_grace_sec, network_none, out, t0);
  if (log == &automatic) {
    phase->capture = NULL;
    finish_failure_log(log, out);
  } else if (log) log->result = *out;
  if (tmpdir[0]) remove_private_tmpdir(tmpdir, &tmp_id);
  return rc;
}

/* Right before an exec. Too late already: nothing starts, and tmtc, which comes to the same end, stops
   the child. (One that is held up between the two starts still, and is stopped as any other) */
#define WAIT_WHEN_LATE() while (timeout_sec > 0.0 && tmt_now_sec() - t0 >= timeout_sec) pause()

/* A process that ended in the group of the command and is not reaped: as long as it is there, the number
   of the group names no other one, also when the command itself is reaped. -1: none could be made */
static pid_t hold_group(pid_t group) {
  pid_t pid = fork();
  if (pid == 0) _exit(setpgid(0, group) == 0 ? 0 : 1);
  if (pid > 0) (void)setpgid(pid, group); /* here as well: whichever comes first */
  return pid;
}

/* What the child says when it cannot start the command; nothing once it has */
static ssize_t read_launch(int fd, int *error) {
  ssize_t got;
  do { got = read(fd, error, sizeof(*error)); } while (got < 0 && errno == EINTR);
  close(fd);
  return got;
}

static int runner_exec(tmt_setup_progress *phase, const char *cmd, const char *cwd, const char *const *extra_env, double timeout_sec,
                       double kill_grace_sec, bool network_none, tmt_proc_result *out, double t0) {
  /* After a signal no command starts (one that trapped it and exited 0 lets the run go on to the
     next): it ends as if the signal had stopped it */
  int pending = (int)g_interrupted_sig;
  if (pending != 0) {
    out->term_sig = pending;
    out->exit_code = 128 + pending;
    out->elapsed_sec = tmt_now_sec() - t0;
    return 0;
  }
  char **child_envp = build_child_envp(extra_env);
  if (!child_envp) {
    out->failure_errno = errno;
    out->failure_step = "environment";
    out->spawn_failed = true;
    return -1;
  }

  /* Serialize pipe()+FD_CLOEXEC+fork() so concurrent worker threads never leak pipe FDs */
  pthread_mutex_lock(&g_spawn_mu);
  /* Again, now that no other launch is under way: a signal that came while waiting here */
  pending = (int)g_interrupted_sig;
  if (pending != 0) {
    pthread_mutex_unlock(&g_spawn_mu);
    free(child_envp);
    out->term_sig = pending;
    out->exit_code = 128 + pending;
    out->elapsed_sec = tmt_now_sec() - t0;
    return 0;
  }
  tmt_output_capture *log = phase ? phase->capture : NULL;
  int out_pipe[2] = {-1, -1};
  int err_pipe[2], launch[2] = {-1, -1};
  if (pipe(launch) != 0 || fcntl(launch[1], F_SETFD, FD_CLOEXEC) != 0 ||
      fcntl(launch[0], F_SETFD, FD_CLOEXEC) != 0 ||
      pipe(err_pipe) != 0) {
    out->failure_errno = errno;
    out->failure_step = "pipe";
    if (launch[0] >= 0) { close(launch[0]); close(launch[1]); }
    pthread_mutex_unlock(&g_spawn_mu);
    free(child_envp);
    out->spawn_failed = true;
    return -1;
  }
  fcntl(err_pipe[0], F_SETFD, FD_CLOEXEC);
  fcntl(err_pipe[1], F_SETFD, FD_CLOEXEC);
  if (fcntl(err_pipe[0], F_SETFL, O_NONBLOCK) < 0) {
    out->failure_errno = errno;
    out->failure_step = "nonblocking stderr";
    close(err_pipe[0]); close(err_pipe[1]);
    close(launch[0]); close(launch[1]);
    pthread_mutex_unlock(&g_spawn_mu);
    free(child_envp);
    out->spawn_failed = true;
    return -1;
  }
  /* A successful test may leave a fixture writing during later tests. Keep its
     stdout on an unlinked file so closing our descriptor cannot cause SIGPIPE. */
  bool file_stdout = log && log->full;
  if (log && !file_stdout && (pipe(out_pipe) != 0 || fcntl(out_pipe[0], F_SETFD, FD_CLOEXEC) != 0 ||
              fcntl(out_pipe[1], F_SETFD, FD_CLOEXEC) != 0 || fcntl(out_pipe[0], F_SETFL, O_NONBLOCK) != 0)) {
    if (out_pipe[0] >= 0) { close(out_pipe[0]); close(out_pipe[1]); }
    out_pipe[0] = out_pipe[1] = -1;
    log->failed = true;
    log = NULL;
  }
  /* A source rebuild's stdout goes to a file removed at once (make 2>&1 sends the signal messages
     there), read after the build. A file, not a pipe: a program the build leaves running writes
     to it later without EPIPE */
  int out_fd = (file_stdout || (t_capture_stdout && !log)) ? open_scratch_file() : -1;
  if (file_stdout && out_fd < 0) log->failed = true;
  /* Made here: a child of a process with several threads may only call async-signal-safe functions */
#ifdef __APPLE__
  char run_dir[PATH_MAX + 32] = "", run_tmpdir[PATH_MAX + 32] = "";
  if (network_none) {
    const char *tmp = NULL;
    for (size_t i = 0; child_envp[i]; i++) if (strncmp(child_envp[i], "TMPDIR=", 7) == 0) tmp = child_envp[i] + 7;
    sandbox_param(run_dir, sizeof(run_dir), "RUN_DIR", cwd && cwd[0] ? cwd : ".");
    sandbox_param(run_tmpdir, sizeof(run_tmpdir), "RUN_TMPDIR", tmp);
  }
#elif defined(__linux__)
  char uid_map[48], gid_map[48];
  snprintf(uid_map, sizeof(uid_map), "%u %u 1", (unsigned)geteuid(), (unsigned)geteuid());
  snprintf(gid_map, sizeof(gid_map), "%u %u 1", (unsigned)getegid(), (unsigned)getegid());
#endif
  /* A signal before the exec must end the child, not go to the handler it has from tmtc */
  sigset_t all, before;
  sigfillset(&all);
  pthread_sigmask(SIG_SETMASK, &all, &before);
  pid_t pid = fork();
  if (pid != 0) {
    int why = errno;
    pthread_sigmask(SIG_SETMASK, &before, NULL);
    errno = why;
  }
  if (pid < 0) {
    out->failure_errno = errno;
    out->failure_step = "fork";
    close(launch[0]);
    close(launch[1]);
    pthread_mutex_unlock(&g_spawn_mu);
    free(child_envp);
    close(err_pipe[0]);
    close(err_pipe[1]);
    if (out_pipe[0] >= 0) { close(out_pipe[0]); close(out_pipe[1]); }
    if (out_fd >= 0) close(out_fd);
    out->spawn_failed = true;
    return -1;
  }

  if (pid == 0) {
    /* Dedicated process group so timeout/interrupt reaps all grandchildren */
    if (setpgid(0, 0) < 0) {
      int why = errno;
      /* On Darwin the two setpgid calls can race: EPERM may precede the
         parent's group change becoming visible. Retry once before exec. */
      if (getpgrp() != getpid() && why == EPERM) {
        (void)poll(NULL, 0, 1);
        if (getpgrp() != getpid() && setpgid(0, 0) < 0) why = errno;
      }
      if (getpgrp() != getpid()) child_launch_failure(launch[1], LAUNCH_GROUP + why, 126);
    }
    for (size_t i = 0; i < STOP_SIGNAL_COUNT; i++) {
      struct sigaction sa;
      if (sigaction(k_stop_signals[i], NULL, &sa) == 0 && sa.sa_handler != SIG_IGN) signal(k_stop_signals[i], SIG_DFL);
    }
    signal(SIGPIPE, SIG_DFL); /* ignored by tmtc alone; an exec would hand that on */
    sigprocmask(SIG_SETMASK, &before, NULL);
    close(err_pipe[0]);
    int devnull = open("/dev/null", O_RDONLY);
    if (devnull >= 0) { dup2(devnull, STDIN_FILENO); close(devnull); }
    if (out_pipe[0] >= 0) {
      close(out_pipe[0]);
      if (dup2(out_pipe[1], STDOUT_FILENO) < 0) child_launch_failure(launch[1], LAUNCH_STDOUT + errno, 126);
      close(out_pipe[1]);
    } else if (out_fd >= 0) {
      if (dup2(out_fd, STDOUT_FILENO) < 0) child_launch_failure(launch[1], LAUNCH_STDOUT + errno, 126);
      close(out_fd);
    } else {
      int devnull_w = open("/dev/null", O_WRONLY);
      if (devnull_w >= 0) { dup2(devnull_w, STDOUT_FILENO); close(devnull_w); }
    }
    dup2(err_pipe[1], STDERR_FILENO);
    close(err_pipe[1]);

    close(launch[0]);
    if (cwd && cwd[0] && chdir(cwd) != 0) child_launch_failure(launch[1], -errno, 126);
    if (network_none) {
#ifdef __APPLE__
      char *argv_net[] = { "sandbox-exec", "-D", run_dir, "-D", run_tmpdir, "-p", (char *)k_loopback_profile,
                           "/bin/sh", "-c", (char *)cmd, NULL };
      WAIT_WHEN_LATE();
      execve("/usr/bin/sandbox-exec", argv_net, child_envp);
      child_launch_failure(launch[1], errno, 126); /* fail closed if sandbox-exec unavailable */
#elif defined(__linux__)
      if (!enter_loopback_network(uid_map, gid_map)) {
        /* Fail closed: the command never runs with the network it was to be kept from */
        int why = errno;
        static const char msg[] =
          "tmtc: --network none needs an unprivileged user and network namespace, which this system refused "
          "(see kernel.unprivileged_userns_clone, kernel.apparmor_restrict_unprivileged_userns, or the "
          "container's seccomp profile)\n";
        ssize_t said = write(STDERR_FILENO, msg, sizeof(msg) - 1);
        (void)said;
        child_launch_failure(launch[1], why + LAUNCH_NETWORK, 126);
      }
#else
      child_launch_failure(launch[1], ENOTSUP + LAUNCH_NETWORK, 126);
#endif
    }
    char *argv_sh[] = { "sh", "-c", (char *)cmd, NULL };
    WAIT_WHEN_LATE();
    execve("/bin/sh", argv_sh, child_envp);
    child_launch_failure(launch[1], errno, 127);
  }

  close(err_pipe[1]);
  if (out_pipe[1] >= 0) close(out_pipe[1]);
  close(launch[1]);
  setpgid(pid, pid);
  double grace = kill_grace_sec > 0.0 ? kill_grace_sec : 0.1;
  pthread_mutex_unlock(&g_spawn_mu);
  free(child_envp);

  int kq = -1;
#ifdef __APPLE__
  kq = kqueue();
  if (kq >= 0) {
    fcntl(kq, F_SETFD, FD_CLOEXEC);
    struct kevent kev;
    EV_SET(&kev, pid, EVFILT_PROC, EV_ADD | EV_ONESHOT, NOTE_EXIT, 0, NULL);
    if (kevent(kq, &kev, 1, NULL, 0, NULL) < 0) {
      close(kq);
      kq = -1;
    }
  }
#endif

  /* Closed as soon as the command has started: many run at a time, and descriptors may be few. One
     that is stopped before its exec is asked again at the end */
  int launch_error = 0;
  ssize_t launch_bytes = -1;

  size_t err_len = 0;
  size_t rt_err_pos = 0;
  char sig_carry[64];
  size_t sig_carry_len = 0;
  build_stdout_scan scan;
  if (log) scan.used = scan.carry_len = 0;
  bool err_eof = false;
  int status = 0;
  bool reaped = false;
  bool status_valid = false;
  char asked = 0; /* the stop: s, or S when what an ended command left is to go too */
  tmt_stop stop = TMT_STOP_GOING;
  tmt_proc_tree tree = { .not_before = tmt_proc_start(pid) }; /* not reaped yet: it is the command's */
  pid_t holder = 0; /* only where the command cannot be asked whether it ended without reaping it */
  bool taken = false; /* it is reaped, and status is known */

  bool stdout_exceeded = false;
  while (!reaped) {
    if (out_pipe[0] >= 0) drain_log_stdout(&out_pipe[0], 16, log, &scan, out);
    /* Drain stderr pipe with bounded chunks per iteration so waitpid/timeout are never starved */
    for (int chunk = 0; chunk < 16 && !err_eof; chunk++) {
      char buf[512];
      ssize_t r = read(err_pipe[0], buf, sizeof(buf));
      if (r > 0) {
        if (log) capture_chunk(log, &log->err, buf, (size_t)r);
        scan_stderr_rt_err(buf, (size_t)r, &rt_err_pos, &out->saw_rt_err);
        scan_build_messages(buf, (size_t)r, sig_carry, &sig_carry_len, out);
        if (err_len + (size_t)r < sizeof(out->stderr_tail)) {
          memcpy(out->stderr_tail + err_len, buf, (size_t)r);
          err_len += (size_t)r;
          out->stderr_tail[err_len] = '\0';
        } else {
          size_t keep = sizeof(out->stderr_tail) - 1;
          size_t take = (size_t)r > keep ? keep : (size_t)r;
          memmove(out->stderr_tail, out->stderr_tail + (err_len - (keep - take)), keep - take);
          memcpy(out->stderr_tail + (keep - take), buf + ((size_t)r - take), take);
          out->stderr_tail[keep] = '\0';
          err_len = keep;
        }
      } else if (r == 0) {
        err_eof = true;
        close(err_pipe[0]);
        err_pipe[0] = -1;
        break;
      } else {
        if (errno == EINTR) continue;
        break; /* EAGAIN / EWOULDBLOCK */
      }
    }

    struct pollfd started = { .fd = launch[0], .events = POLLIN }; /* -1 once read: ignored */
    if (poll(&started, 1, 0) > 0) {
      launch_bytes = read_launch(launch[0], &launch_error);
      launch[0] = -1;
    }

    /* Detect child exit without reaping first so its PID/PGID cannot be reused before group SIGKILL */
    siginfo_t si;
    memset(&si, 0, sizeof(si));
    int wid = taken ? 0 : waitid(P_PID, (id_t)pid, &si, WEXITED | WNOHANG | WNOWAIT);
    if (wid < 0 && errno != ECHILD && errno != EINTR) { /* a container's filter */
      if (holder == 0) holder = hold_group(pid);
      taken = waitpid(pid, &status, WNOHANG) == pid;
      wid = 0;
    }
    if (taken) {
      si.si_pid = pid;
      si.si_code = WIFSIGNALED(status) ? CLD_KILLED : CLD_EXITED;
      si.si_status = WIFSIGNALED(status) ? WTERMSIG(status) : WEXITSTATUS(status);
    }
    bool ended = wid == 0 && si.si_pid == pid;
    if (wid < 0 && errno == ECHILD) {
      /* Child was already reaped externally; exit status is unknown, do not signal PGID */
      out->failure_errno = errno;
      status_valid = false;
      reaped = true;
      break;
    }

    double now = tmt_now_sec();
    if (phase && phase->interval > 0 && now - phase->last >= phase->interval) {
      fprintf(stderr, "[tmtc] setup %s %zu/%zu completed elapsed=%.2fs\n",
              phase->name, phase->done, phase->total, now - phase->start);
      fflush(stderr);
      phase->last = now;
    }
    /* One that ended by itself just as tmtc was told to stop keeps what it left running */
    bool late = timeout_sec > 0.0 && (now - t0) >= timeout_sec;
    /* One that something else stopped did not end by itself: the rest of it goes as well, before tmtc
       looks at what it wrote. A crash is an end of its own */
    bool outside = si.si_status == SIGTERM || si.si_status == SIGKILL || si.si_status == SIGINT || si.si_status == SIGHUP;
    bool killed_too = ended && si.si_code != CLD_EXITED && (g_interrupted_sig != 0 || outside);
    struct stat stdout_stat;
    if (!stdout_exceeded && out_fd >= 0 && fstat(out_fd, &stdout_stat) == 0 && stdout_stat.st_size > (64 << 20)) {
      fprintf(stderr, "[tmtc] stdout exceeded 64 MiB; stopping command and its process group\n");
      stdout_exceeded = true;
      asked = 'S';
      if (stop == TMT_STOP_LEFT) stop = TMT_STOP_GOING;
    }
    if (asked == 0 && !ended && (late || g_interrupted_sig != 0)) {
      if (late) out->timed_out = true;
      asked = 's';
    } else if (asked != 'S' && killed_too && (asked == 0 || stop == TMT_STOP_LEFT)) {
      asked = 'S';
      stop = TMT_STOP_GOING;
    }
    if (asked && stop == TMT_STOP_GOING) stop = tmt_stop_step(&tree, pid, grace, asked == 'S');
    bool over = stop == TMT_STOP_DONE || stop == TMT_STOP_FORCED;
    if (over) out->forced_kill = stop == TMT_STOP_FORCED;
    if (over || (ended && (asked == 0 || stop == TMT_STOP_LEFT))) {
      pid_t wr = taken ? pid : -1;
      while (!taken && (wr = waitpid(pid, &status, WNOHANG)) < 0 && errno == EINTR) {}
      if (wr == 0) {
        /* Never block on a group signal that may have missed the unreaped leader. */
        if (over) {
          (void)kill(-pid, SIGKILL);
          (void)kill(pid, SIGKILL);
        }
        poll(NULL, 0, 2);
        continue;
      }
      status_valid = (wr == pid);
      if (!status_valid) out->failure_errno = errno;
      reaped = true;
      break;
    }

    int wait_ms = 20;
    struct pollfd pfds[3];
    nfds_t nfds = 0;
    if (out_pipe[0] >= 0) pfds[nfds++] = (struct pollfd){ .fd = out_pipe[0], .events = POLLIN };
    if (!err_eof) pfds[nfds++] = (struct pollfd){ .fd = err_pipe[0], .events = POLLIN };
    if (kq >= 0 && !ended) pfds[nfds++] = (struct pollfd){ .fd = kq, .events = POLLIN };
    poll(pfds, nfds, wait_ms);
  }

  tmt_proc_tree_free(&tree);
  if (holder > 0) while (waitpid(holder, NULL, 0) < 0 && errno == EINTR) {}

  /* Drain remaining buffered stderr until EAGAIN/EOF (capped at 1 MiB so orphan writers cannot starve parent) */
  if (!err_eof && err_pipe[0] >= 0) {
    for (int chunk = 0; chunk < 4096; chunk++) {
      char buf[256];
      ssize_t r = read(err_pipe[0], buf, sizeof(buf));
      if (r < 0) {
        if (errno == EINTR) continue;
        break; /* EAGAIN / EWOULDBLOCK */
      }
      if (r == 0) break;
      if (log) capture_chunk(log, &log->err, buf, (size_t)r);
      scan_stderr_rt_err(buf, (size_t)r, &rt_err_pos, &out->saw_rt_err);
        scan_build_messages(buf, (size_t)r, sig_carry, &sig_carry_len, out);
      if (err_len + (size_t)r < sizeof(out->stderr_tail)) {
        memcpy(out->stderr_tail + err_len, buf, (size_t)r);
        err_len += (size_t)r;
        out->stderr_tail[err_len] = '\0';
      } else {
        size_t keep = sizeof(out->stderr_tail) - 1;
        size_t take = (size_t)r > keep ? keep : (size_t)r;
        memmove(out->stderr_tail, out->stderr_tail + (err_len - (keep - take)), keep - take);
        memcpy(out->stderr_tail + (keep - take), buf + ((size_t)r - take), take);
        out->stderr_tail[keep] = '\0';
        err_len = keep;
      }
    }
    close(err_pipe[0]);
  }
  if (out_pipe[0] >= 0) {
    drain_log_stdout(&out_pipe[0], 256, log, &scan, out);
    if (out_pipe[0] >= 0) close(out_pipe[0]);
  }
  if (out_fd >= 0) {
    if (t_capture_stdout) scan_file_for_signals(out_fd, out);
    if (file_stdout && (stdout_exceeded || !status_valid || !WIFEXITED(status) || WEXITSTATUS(status) || out->timed_out)) {
      /* Read a fixed snapshot without moving a surviving writer's offset. */
      struct stat st;
      if (fstat(out_fd, &st)) log->failed = true;
      else {
        char chunk[16384];
        for (off_t pos = 0; pos < st.st_size;) {
          off_t remaining = st.st_size - pos;
          size_t want = remaining < (off_t)sizeof(chunk) ? (size_t)remaining : sizeof(chunk);
          ssize_t n = pread(out_fd, chunk, want, pos);
          if (n < 0 && errno == EINTR) continue;
          if (n <= 0) { log->failed = true; break; }
          capture_chunk(log, &log->out, chunk, (size_t)n);
          pos += n;
          if (log->out.truncated && st.st_size - pos > (off_t)sizeof(log->out.tail))
            pos = st.st_size - (off_t)sizeof(log->out.tail);
        }
      }
    }
    /* emptied: a program the build left running writes on at its own offset, but what came
       before is not kept */
    if (ftruncate(out_fd, 0) != 0) { /* nothing more to do */ }
    close(out_fd);
  }
  if (kq >= 0) close(kq);

  /* Only pre-exec failures write here. The shell can itself return 126 or 127. */
  if (launch[0] >= 0) launch_bytes = read_launch(launch[0], &launch_error);
  out->elapsed_sec = tmt_now_sec() - t0;
  if (launch_bytes == (ssize_t)sizeof(launch_error)) {
    if (launch_error >= LAUNCH_GROUP) {
      out->failure_step = "setpgid";
      out->failure_errno = launch_error - LAUNCH_GROUP;
    } else if (launch_error >= LAUNCH_STDOUT) {
      out->failure_step = "redirect stdout";
      out->failure_errno = launch_error - LAUNCH_STDOUT;
    } else {
      bool network = launch_error >= LAUNCH_NETWORK;
      out->failure_step = launch_error < 0 ? "chdir" : network ? "network isolation" : "execve";
      out->failure_errno = network ? launch_error - LAUNCH_NETWORK : abs(launch_error);
    }
    out->spawn_failed = true;
    out->exit_code = -1;
    return -1;
  }
  if (stdout_exceeded) {
    out->failure_step = "stdout exceeded 64 MiB";
    out->failure_errno = EFBIG;
    out->spawn_failed = true;
    out->exit_code = -1;
    return -1;
  }
  if (!status_valid) {
    out->failure_step = "wait";
    out->spawn_failed = true;
    out->exit_code = -1;
    return -1;
  }
  if (out->timed_out && !out->forced_kill) {
    out->grace_exited = true;
  }
  if (WIFEXITED(status)) {
    out->exit_code = WEXITSTATUS(status);
  } else if (WIFSIGNALED(status)) {
    out->term_sig = WTERMSIG(status);
    out->exit_code = 128 + out->term_sig;
  }
  return 0;
}
