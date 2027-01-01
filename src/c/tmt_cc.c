#define _POSIX_C_SOURCE 200809L
#define _XOPEN_SOURCE 700
#ifdef __APPLE__
#define _DARWIN_C_SOURCE
#endif

#include "tmt_internal.h"
#include "tmt_gate_policy.h"

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <libgen.h>
#include <dirent.h>
#include <limits.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/uio.h>
#include <sys/wait.h>
#include <unistd.h>

typedef struct arg_vec_s {
  char **items;
  int count;
  int cap;
} arg_vec;

static void av_push(arg_vec *v, const char *s) {
  if (v->count + 1 >= v->cap) {
    int ncap = v->cap ? v->cap * 2 : 32;
    char **p = (char **)realloc(v->items, (size_t)ncap * sizeof(char *));
    if (!p) return;
    v->items = p;
    v->cap = ncap;
  }
  v->items[v->count++] = strdup(s);
  v->items[v->count] = NULL;
}

static void av_free(arg_vec *v) {
  for (int i = 0; i < v->count; i++) free(v->items[i]);
  free(v->items);
  memset(v, 0, sizeof(*v));
}

/* Why a response file was not expanded, once for each: the arguments of a command are read several
   times. Its name stays an argument, so the compiler reads or refuses it, but the inputs and flags
   it holds are not known here */
static void response_file_problem(const char *arg, const char *why) {
  static arg_vec told;
  for (int i = 0; i < told.count; i++) {
    if (strcmp(told.items[i], arg) == 0) return;
  }
  av_push(&told, arg);
  char clean[PATH_MAX];
  tmt_sanitize_terminal(arg, clean, sizeof(clean));
  fprintf(stderr, "tmt-cc: warning: response file %s not expanded: %s\n", clean, why);
}

/* @rpath/lib.dylib, @loader_path, ...: a path for dyld, not a response file */
static bool dyld_path(const char *arg) {
  static const char *const names[] = { "@rpath", "@loader_path", "@executable_path" };
  for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
    size_t n = strlen(names[i]);
    if (strncmp(arg, names[i], n) == 0 && (arg[n] == '/' || arg[n] == '\0')) return true;
  }
  return false;
}

/* The arguments a response file holds. A quoted empty one ("") is an argument too */
static void split_response(const char *p, arg_vec *out) {
  for (;;) {
    while (isspace((unsigned char)*p)) p++;
    if (!*p) return;
    tmt_strbuf tok;
    sb_init(&tok);
    char quote = 0;
    while (*p && (quote || !isspace((unsigned char)*p))) {
      if (quote && *p == quote) { quote = 0; p++; }
      else if (!quote && (*p == '"' || *p == '\'')) quote = *p++;
      else {
        if (*p == '\\' && p[1]) p++;
        sb_append(&tok, p++, 1);
      }
    }
    av_push(out, tok.data ? tok.data : "");
    sb_free(&tok);
  }
}

/* Response files inside response files are followed this deep */
#define TMT_RESPONSE_DEPTH_MAX 8

/* Recursively expand @response files */
static void expand_args(int argc, char **argv, arg_vec *out, int depth) {
  for (int i = 0; i < argc; i++) {
    const char *a = argv[i];
    if (a[0] == '@' && a[1] != '\0') {
      char *buf = NULL;
      size_t len = 0;
      if (depth > TMT_RESPONSE_DEPTH_MAX) {
        response_file_problem(a, "nested too deep");
      } else {
        errno = 0;
        buf = tmt_read_file(a + 1, &len);
        if (!buf && !dyld_path(a)) response_file_problem(a, errno ? strerror(errno) : "cannot be read");
      }
      if (buf) {
        arg_vec sub = {0};
        split_response(buf, &sub);
        expand_args(sub.count, sub.items, out, depth + 1);
        av_free(&sub);
        free(buf);
        continue;
      }
    }
    av_push(out, a);
  }
}

/* The arguments after flag that are its values */
static int option_values(const char *flag) {
  int values = 0;
  if (flag[0] != '-') return 0;
  (void)tmt_cc_flag_class(flag, &values);
  return strcmp(flag, "--output") == 0 ? 1 : values;
}

/* After "--" every argument is an input, also one that starts with '-'. The arguments are put as
   the same command without it (-x.c as ./-x.c), so that whatever is added to them later, before or
   after an input, is still read as an option */
static void resolve_double_dash(arg_vec *args) {
  int at = 0;
  while (at < args->count && strcmp(args->items[at], "--") != 0) at += 1 + option_values(args->items[at]);
  if (at >= args->count) return;
  arg_vec out = {0};
  for (int i = 0; i < args->count; i++) {
    const char *a = args->items[i];
    if (i == at) continue;
    if (i < at || a[0] != '-' || !a[1]) { /* "-" is standard input still */
      av_push(&out, a);
      continue;
    }
    tmt_strbuf path;
    sb_init(&path);
    if (sb_appendf(&path, "./%s", a) == 0) av_push(&out, path.data);
    sb_free(&path);
  }
  av_free(args);
  *args = out;
}

/* The command's arguments as every step below reads them */
static void read_command_args(int argc, char **argv, arg_vec *args) {
  expand_args(argc - 1, argv + 1, args, 0);
  resolve_double_dash(args);
}

/* Commands with more bytes of arguments than this are run through a response file: the system's
   limit covers the environment too, and expanding the build's own response file may pass it */
#define TMT_ARGV_BYTES_MAX 65536

static size_t argv_bytes(char *const *argv) {
  size_t n = 0;
  for (int i = 0; argv[i]; i++) n += strlen(argv[i]) + 1;
  return n;
}

/* argv[1..] as a temporary response file; path is empty and errno set when it cannot be written */
static bool write_response_file(char *const *argv, char path[PATH_MAX]) {
  tmt_strbuf text;
  sb_init(&text);
  bool ok = true;
  for (int i = 1; ok && argv[i]; i++) {
    ok = sb_append(&text, "\"", 1) == 0;
    for (const char *p = argv[i]; ok && *p; p++) {
      if (*p == '"' || *p == '\\') ok = sb_append(&text, "\\", 1) == 0;
      ok = ok && sb_append(&text, p, 1) == 0;
    }
    ok = ok && sb_append(&text, "\"\n", 2) == 0;
  }
  const char *tmp = getenv("TMPDIR");
  int n = snprintf(path, PATH_MAX, "%s/tmt-cc-XXXXXX", tmp && tmp[0] ? tmp : "/tmp");
  if (!ok) errno = ENOMEM;
  else if (n >= PATH_MAX) errno = ENAMETOOLONG;
  int fd = ok && n < PATH_MAX ? mkstemp(path) : -1;
  if (fd < 0) {
    path[0] = '\0';
    sb_free(&text);
    return false;
  }
  for (size_t off = 0; ok && off < text.len;) {
    ssize_t w = write(fd, text.data + off, text.len - off);
    if (w < 0 && errno == EINTR) continue;
    if (w <= 0) ok = false;
    else off += (size_t)w;
  }
  int why = errno;
  sb_free(&text);
  if (close(fd) != 0 && ok) {
    why = errno;
    ok = false;
  }
  if (!ok) {
    unlink(path);
    path[0] = '\0';
    errno = why;
  }
  return ok;
}

/* fork and execvp, standard error to err_fd (-1: ours). -1 when the program did not start, *why
   then being the errno of the step that failed */
static pid_t fork_exec(char *const *argv, int err_fd, int *why) {
  int status_fds[2]; /* closed by a successful exec, else given its errno */
  *why = 0;
  if (pipe(status_fds) != 0) {
    *why = errno;
    return -1;
  }
  fcntl(status_fds[0], F_SETFD, FD_CLOEXEC);
  fcntl(status_fds[1], F_SETFD, FD_CLOEXEC);
  pid_t pid = fork();
  if (pid == 0) {
    if (err_fd >= 0) dup2(err_fd, STDERR_FILENO);
    execvp(argv[0], argv);
    int err = errno;
    ssize_t w = write(status_fds[1], &err, sizeof(err));
    (void)w;
    _exit(127);
  }
  if (pid < 0) *why = errno;
  close(status_fds[1]);
  if (pid > 0) {
    ssize_t n;
    while ((n = read(status_fds[0], why, sizeof(*why))) < 0 && errno == EINTR) {}
    if (n != (ssize_t)sizeof(*why)) *why = 0;
    else {
      while (waitpid(pid, NULL, 0) < 0 && errno == EINTR) {}
      pid = -1;
    }
  }
  close(status_fds[0]);
  return pid;
}

/* Starts a command, through a response file (rsp, empty without one) when its arguments are too
   long. -1 when it cannot be started, the reason on stderr; else finish_command waits for it */
static pid_t start_command(char *const *argv, int err_fd, char rsp[PATH_MAX]) {
  char at[PATH_MAX + 1];
  char *via_rsp[] = { argv[0], at, NULL };
  bool several = argv[0] && argv[1] && argv[2];
  int why = 0;
  rsp[0] = '\0';
  if (several && argv_bytes(argv) > TMT_ARGV_BYTES_MAX) (void)write_response_file(argv, rsp);
  for (;;) {
    snprintf(at, sizeof(at), "@%s", rsp);
    pid_t pid = fork_exec(rsp[0] ? via_rsp : argv, err_fd, &why);
    if (pid >= 0) return pid;
    if (why != E2BIG || rsp[0] || !several) break;
    if (!write_response_file(argv, rsp)) {
      fprintf(stderr, "tmt-cc: cannot write a response file for a long command: %s\n", strerror(errno));
      break;
    }
  }
  char clean[PATH_MAX];
  tmt_sanitize_terminal(argv[0], clean, sizeof(clean));
  fprintf(stderr, "tmt-cc: cannot run %s: %s\n", clean, strerror(why));
  if (rsp[0]) unlink(rsp);
  return -1;
}

/* The exit status of a command, as a shell gives it */
static int finish_command(pid_t pid, const char *rsp) {
  int status = 0;
  pid_t done;
  while ((done = waitpid(pid, &status, 0)) < 0 && errno == EINTR) {}
  if (rsp[0]) unlink(rsp);
  if (done < 0) return 127;
  if (WIFEXITED(status)) return WEXITSTATUS(status);
  if (WIFSIGNALED(status)) return 128 + WTERMSIG(status);
  return 1;
}

static int run_argv_sync(char *const *argv) {
  char rsp[PATH_MAX];
  pid_t pid = start_command(argv, -1, rsp);
  return pid < 0 ? 127 : finish_command(pid, rsp);
}

/* run_argv_sync for the instrumented compile: its stderr still reaches ours, and the first line
   naming an error is kept for inst-failures.log (tabs and line breaks as spaces) */
static int run_argv_first_error(char *const *argv, char *first_err, size_t cap) {
  first_err[0] = '\0';
  int fds[2];
  if (pipe(fds) != 0) return run_argv_sync(argv);
  fcntl(fds[0], F_SETFD, FD_CLOEXEC);
  fcntl(fds[1], F_SETFD, FD_CLOEXEC);
  char rsp[PATH_MAX];
  pid_t pid = start_command(argv, fds[1], rsp);
  close(fds[1]);
  if (pid < 0) {
    close(fds[0]);
    return 127;
  }
  char line[512];
  size_t ll = 0;
  bool overflow = false;
  char buf[4096];
  for (;;) {
    ssize_t n = read(fds[0], buf, sizeof(buf));
    if (n < 0 && errno == EINTR) continue;
    if (n <= 0) break;
    ssize_t w = write(2, buf, (size_t)n);
    (void)w;
    for (ssize_t i = 0; i < n && !first_err[0]; i++) {
      if (buf[i] != '\n') {
        if (ll + 1 < sizeof(line)) line[ll++] = buf[i] == '\t' || buf[i] == '\r' ? ' ' : buf[i];
        else overflow = true;
        continue;
      }
      line[ll] = '\0';
      if (strstr(line, "error:") || strstr(line, "error :")) snprintf(first_err, cap, "%s%s", line, overflow ? "..." : "");
      ll = 0;
      overflow = false;
    }
  }
  close(fds[0]);
  if (!first_err[0] && ll > 0) { /* a last line with no line break */
    line[ll] = '\0';
    if (strstr(line, "error:") || strstr(line, "error :")) snprintf(first_err, cap, "%s%s", line, overflow ? "..." : "");
  }
  return finish_command(pid, rsp);
}

/* The instrumented TU names the runtime header by its full path: a header of the project with the
   same name neither hides it nor is hidden by it (no -I to the runtime directory) */
static char *include_runtime_by_path(const char *inst_src, size_t *inst_len, const char *rt_dir) {
  static const char line[] = "#include \"tmt_c_rt.h\"\n";
  const char *at = strstr(inst_src, line);
  if (!at || strpbrk(rt_dir, "\"\\\n\r")) return NULL;
  size_t pre = (size_t)(at - inst_src), ll = sizeof(line) - 1, rl = strlen(rt_dir);
  size_t len = *inst_len - ll + rl + 24;
  char *out = (char *)malloc(len + 1);
  if (!out) return NULL;
  int n = snprintf(out, len + 1, "%.*s#include \"%s/tmt_c_rt.h\"\n%s", (int)pre, inst_src, rt_dir, at + ll);
  if (n < 0 || (size_t)n > len) {
    free(out);
    return NULL;
  }
  *inst_len = (size_t)n;
  return out;
}

/* The instrumented unit lies elsewhere than its source, so a quoted #include of the source's own
   directory is written with its full path. An -iquote of that directory would also be searched for
   the includes nested in the project's headers, before the -I that the plain compile finds them by.
   NULL when that cannot be done for every include (a macro names one, __has_include asks for one):
   the caller then falls back to -iquote */
static char *include_own_dir_by_path(const char *src, size_t *len, const char *own_dir) {
  if (strpbrk(own_dir, "\"\\\n\r") || strstr(src, "__has_include") || strstr(src, "__has_embed") ||
      strstr(src, "include_next")) return NULL;
  tmt_strbuf out;
  sb_init(&out);
  bool ok = true;
  for (const char *line = src, *next; *line && ok; line = next) {
    const char *nl = strchr(line, '\n');
    next = nl ? nl + 1 : line + strlen(line);
    const char *p = line + strspn(line, " \t");
    const char *name = NULL, *close_quote = NULL;
    if (*p == '#') {
      p += 1 + strspn(p + 1, " \t");
      size_t word = strspn(p, "abcdefghijklmnopqrstuvwxyz_");
      if (word == 5 && memcmp(p, "embed", 5) == 0) ok = false;
      if ((word == 7 && memcmp(p, "include", 7) == 0) || (word == 6 && memcmp(p, "import", 6) == 0)) {
        p += word + strspn(p + word, " \t");
        if (*p == '"') {
          name = p + 1;
          close_quote = memchr(name, '"', (size_t)(next - name));
        }
        if (*p != '<' && !close_quote) ok = false;
      }
    }
    char path[PATH_MAX];
    int n = close_quote && *name != '/' ? snprintf(path, sizeof(path), "%s/%.*s", own_dir, (int)(close_quote - name), name) : 0;
    if (n > 0 && (size_t)n < sizeof(path) && access(path, F_OK) == 0) {
      sb_append(&out, line, (size_t)(name - line));
      sb_append(&out, path, (size_t)n);
      sb_append(&out, close_quote, (size_t)(next - close_quote));
    } else {
      sb_append(&out, line, (size_t)(next - line));
    }
  }
  if (!ok || !out.data) {
    sb_free(&out);
    return NULL;
  }
  *len = out.len;
  return out.data;
}

static bool has_ext(const char *path, const char *ext) {
  size_t lp = strlen(path), le = strlen(ext);
  return lp > le && strcmp(path + lp - le, ext) == 0;
}

/* A static archive, whatever its name. A universal one is known by its extension alone */
static bool archive_file(const char *path) {
  struct stat st;
  return stat(path, &st) == 0 && S_ISREG(st.st_mode) && (has_ext(path, ".a") || tmt_file_is_archive(path));
}

static bool path_in_scope(const char *abs_path, const char *project_root,
                          const char *inc_env, const char *exc_env, char rel_out[512]) {
  size_t rlen = strlen(project_root);
  if (strncmp(abs_path, project_root, rlen) != 0) return false;
  if (abs_path[rlen] != '/' && abs_path[rlen] != '\0') return false;
  const char *rel = abs_path + rlen;
  if (*rel == '/') rel++;
  if (!rel[0]) return false;
  snprintf(rel_out, 512, "%s", rel);

  if (exc_env && exc_env[0]) {
    char *tmp = strdup(exc_env);
    if (!tmp) return false;
    bool excluded = false;
    for (char *tok = strtok(tmp, ":"); tok; tok = strtok(NULL, ":")) {
      if (tmt_path_matches_pattern(project_root, tok, rel)) { excluded = true; break; }
    }
    free(tmp);
    if (excluded) return false;
  }
  if (inc_env && inc_env[0]) {
    char *tmp = strdup(inc_env);
    if (!tmp) return false;
    bool matched = false;
    for (char *tok = strtok(tmp, ":"); tok; tok = strtok(NULL, ":")) {
      if (tmt_path_matches_pattern(project_root, tok, rel)) { matched = true; break; }
    }
    free(tmp);
    if (!matched) return false;
  }
  return true;
}

static bool lock_fd(int fd, bool lock) {
  struct flock fl;
  memset(&fl, 0, sizeof(fl));
  fl.l_type = lock ? F_WRLCK : F_UNLCK;
  fl.l_whence = SEEK_SET;
  int rc;
  while ((rc = fcntl(fd, F_SETLKW, &fl)) < 0 && errno == EINTR) {}
  return rc == 0;
}

/* Choose and reserve a TU's range in one critical section (verification/tla/SlotReserve.tla).
   If only the smaller range fits, leave switched operators to source replay. If neither fits,
   reserve nothing and use the source range for the marker as well. UINT32_MAX signals an I/O error. */
static uint32_t reserve_ids(const char *workdir, const char *counter, uint32_t all, uint32_t rest,
                            uint32_t limit, uint32_t capacity, uint32_t *reserved) {
  char path[1024], buf[64] = {0};
  int len = snprintf(path, sizeof(path), "%s/%s", workdir, counter);
  if (len < 0 || (size_t)len >= sizeof(path)) return UINT32_MAX;
  int fd = open(path, O_CREAT | O_RDWR, 0644);
  if (fd < 0) return UINT32_MAX;
  uint32_t base = UINT32_MAX;
  if (!lock_fd(fd, true)) goto done;
  ssize_t n = read(fd, buf, sizeof(buf) - 1);
  if (n < 0) goto done;
  char *end;
  unsigned long used = strtoul(buf, &end, 10);
  if (used > capacity || (n && (end == buf || (*end == '\n' ? end + 1 : end) != buf + n))) goto done;
  uint32_t cur = (uint32_t)used;
  *reserved = tmt_switches_fit(cur, all, limit) ? all : tmt_switches_fit(cur, rest, capacity) ? rest : 0u;
  if (*reserved) {
    /* The counter only grows, so the new decimal representation cannot be shorter. */
    int wlen = snprintf(buf, sizeof(buf), "%u\n", cur + *reserved);
    if (wlen <= 0 || pwrite(fd, buf, (size_t)wlen, 0) != wlen) goto done;
  }
  base = cur;
done:
  close(fd); /* releases the record lock */
  return base;
}

/* Which probes unswitch_sites leaves out: those of switched operators, of && and || as well, or all */
typedef enum { UNSWITCH_OPERATORS, UNSWITCH_LOGIC, UNSWITCH_ALL } unswitch_scope;

/* Leaves the sites of the scope to source replay. Whether there were any */
static bool unswitch_sites(tmt_site_list *sites, unswitch_scope scope, const char *why) {
  bool any = false;
  for (size_t i = 0; i < sites->count; i++) {
    tmt_site *s = &sites->items[i];
    if (!s->probe_eligible || !(scope == UNSWITCH_ALL || tmt_rule_is_switched(s->rule) ||
                                (scope == UNSWITCH_LOGIC && s->rule == TMT_RULE_LOGICAL_OP))) continue;
    s->probe_eligible = 0;
    snprintf(s->skip_reason, sizeof(s->skip_reason), "%s", why);
    any = true;
  }
  return any;
}

/* The compiler refused the instrumented source. A switched operator, or && and ||, may stand where it takes no
   statement expression, and a comparison where it takes no call (a constexpr a macro hides from the scan): they lose
   their probes in three steps, so that no more of them than needed are judged by rebuilding. Whether a step was left
   to try */
static bool unswitch_refused(tmt_site_list *sites) {
  static const char why[] = "probe-not-compiled";
  return unswitch_sites(sites, UNSWITCH_OPERATORS, why) || unswitch_sites(sites, UNSWITCH_LOGIC, why) ||
         unswitch_sites(sites, UNSWITCH_ALL, why);
}

/* The rules a run wants (--rule, --exclude-rule): any but those left out, or of the ones asked for alone */
typedef struct {
  bool any_only, only[TMT_RULE_LAST + 1], except[TMT_RULE_LAST + 1];
} wanted_rules;

/* Leaves out the probes that no mutant the run wants would use. The sites stay in the record */
static void drop_unwanted_probes(tmt_site_list *sites, const wanted_rules *w) {
  for (size_t i = 0; i < sites->count; i++) {
    bool used = false;
    for (uint32_t r = 1; r <= TMT_RULE_LAST && !used; r++) {
      used = tmt_probe_serves(sites->items[i].rule, r) && (!w->any_only || w->only[r]) && !w->except[r];
    }
    if (!used) sites->items[i].probe_eligible = 0;
  }
}

/* Probe IDs are below TMT_RT_MAX_SITES, source IDs start at TMT_SOURCE_SITE_BASE.
   The first ID also identifies the TU in its object marker. */
static uint32_t assign_site_ids(const char *workdir, tmt_site_list *sites) {
  uint32_t n_probe = 0, n_kept = 0;
  for (size_t i = 0; i < sites->count; i++) {
    const tmt_site *s = &sites->items[i];
    if (!s->probe_eligible || s->ignored) continue;
    n_probe++;
    n_kept += !tmt_rule_is_switched(s->rule);
  }
  uint32_t reserved = 0;
  uint32_t base = reserve_ids(workdir, "site_counter.dat", n_probe, n_kept,
                              TMT_RT_SWITCH_SITES, TMT_RT_MAX_SITES, &reserved);
  if (base == UINT32_MAX) return UINT32_MAX;
  if (reserved < n_probe) {
    unswitch_sites(sites, reserved ? UNSWITCH_OPERATORS : UNSWITCH_ALL, "probe-slots");
  }
  uint32_t n_other = (uint32_t)sites->count - reserved;
  uint32_t other = 0;
  if (n_other) {
    uint32_t count = 0;
    uint32_t start = reserve_ids(workdir, "site_counter_source.dat", n_other, 0u,
                                 TMT_SOURCE_SITE_BASE, TMT_SOURCE_SITE_BASE, &count);
    if (start == UINT32_MAX || !count) return UINT32_MAX;
    other = TMT_SOURCE_SITE_BASE + start;
    if (!reserved) base = other;
  }
  uint32_t p = 0, q = 0;
  for (size_t i = 0; i < sites->count; i++) {
    tmt_site *st = &sites->items[i];
    st->site_id = st->probe_eligible && !st->ignored ? base + p++ : other + q++;
  }
  return base;
}

static void append_expected_obj(const char *workdir, const char *obj_path) {
  char path[1024];
  snprintf(path, sizeof(path), "%s/expected-objs.log", workdir);
  int fd = open(path, O_CREAT | O_WRONLY | O_APPEND, 0644);
  if (fd < 0) return;
  lock_fd(fd, true);
  size_t plen = strlen(obj_path);
  ssize_t w1 = write(fd, obj_path, plen);
  ssize_t w2 = write(fd, "\n", 1);
  (void)w1; (void)w2;
  lock_fd(fd, false);
  close(fd);
}

/* An instrumented output written (TMT_OUTPUTS_LOG): "<dev>\t<ino>\t<size>\t<mtime s>\t<mtime ns>\t<kind>\t
   <dev of its directory>\t<ino of it>\t<abs path>",
   so that tmtc can remove it at the end of the run if nothing has rewritten it since */
/* A file's identity and last write, to tell whether a command wrote it */
typedef struct { bool exists; struct stat st; } out_state;

static out_state output_state(const char *path) {
  out_state o;
  memset(&o, 0, sizeof(o));
  o.exists = lstat(path, &o.st) == 0;
  return o;
}

static bool state_changed(const out_state *before, const struct stat *after) {
  return !before->exists || after->st_dev != before->st.st_dev || after->st_ino != before->st.st_ino ||
         after->st_size != before->st.st_size ||
         TMT_STAT_MTIME(*after).tv_sec != TMT_STAT_MTIME(before->st).tv_sec ||
         TMT_STAT_MTIME(*after).tv_nsec != TMT_STAT_MTIME(before->st).tv_nsec;
}

static bool output_written(const out_state *before, const char *path) {
  out_state after = output_state(path);
  return after.exists && state_changed(before, &after.st);
}

/* The directory a file stands in, open, so that the file and the directory that are recorded belong
   together: nothing is deleted from or put back into another one */
static int open_directory_of(const char *path, struct stat *st) {
  char dir[PATH_MAX];
  const char *slash = strrchr(path, '/');
  snprintf(dir, sizeof(dir), "%.*s", slash > path ? (int)(slash - path) : 1, path);
  memset(st, 0, sizeof(*st));
  int fd = open(dir, OPEN_DIR_FLAGS);
  if (fd >= 0 && fstat(fd, st) != 0) {
    close(fd);
    fd = -1;
  }
  return fd;
}

/* One file in one directory, both open: all that is found out about it, copied from it and logged of it
   is of this very file, whatever its name, or that of its directory, comes to stand for meanwhile */
typedef struct {
  char path[PATH_MAX];
  struct stat dir, st;
  bool exists;
  int dirfd, fd; /* fd: -1 when it is no regular file, or cannot be read (unreadable tells why) */
  int unreadable;
} seen_file;

static void unsee(seen_file *f) {
  if (f->fd >= 0) close(f->fd);
  if (f->dirfd >= 0) close(f->dirfd);
  f->fd = f->dirfd = -1;
}

/* path: absolute, its links resolved. A file that does not exist leaves the directory open */
static void see_resolved(const char *path, seen_file *f) {
  memset(f, 0, sizeof(*f));
  f->fd = -1;
  snprintf(f->path, sizeof(f->path), "%s", path);
  f->dirfd = open_directory_of(path, &f->dir);
  if (f->dirfd < 0) return;
  const char *name = strrchr(path, '/') + 1;
  f->exists = fstatat(f->dirfd, name, &f->st, AT_SYMLINK_NOFOLLOW) == 0;
  if (!f->exists || !S_ISREG(f->st.st_mode)) return;
  f->fd = openat(f->dirfd, name, O_RDONLY | O_CLOEXEC | O_NONBLOCK | O_NOFOLLOW);
  if (f->fd < 0) {
    f->unreadable = errno;
    f->exists = errno != ENOENT;
  } else if (fstat(f->fd, &f->st) != 0) {
    f->unreadable = errno;
    close(f->fd);
    f->fd = -1;
  }
}

/* The regular file path names, through links. False without one (nothing is left open then) */
static bool see_file(const char *path, seen_file *f) {
  char abs_path[PATH_MAX];
  memset(f, 0, sizeof(*f));
  f->fd = f->dirfd = -1;
  if (!path || !realpath(path, abs_path)) return false;
  see_resolved(abs_path, f);
  if (f->exists && S_ISREG(f->st.st_mode)) return true;
  unsee(f);
  return false;
}

/* (1, 0, or -1 when it cannot be read) */
/* Whether a file holds instrumented code: every instrumented translation unit carries the
   marker instrument.c writes (a program of plain sources does not, whatever it links) */
static int look_for_instrumented_code(const seen_file *f) {
  /* Put together at run time: tmtc's own binary must not hold the marker */
  static const char part1[] = "tmt-c-", part2[] = "instrumented-tu";
  char mark[32];
  volatile size_t l1 = sizeof(part1) - 1, l2 = sizeof(part2) - 1;
  memcpy(mark, part1, l1);
  memcpy(mark + l1, part2, l2);
  size_t ml = l1 + l2;
  if (f->fd < 0 || lseek(f->fd, 0, SEEK_SET) != 0) return -1;
  char buf[65536 + 32];
  size_t keep = 0;
  bool found = false;
  for (;;) {
    ssize_t r = read(f->fd, buf + keep, sizeof(buf) - 32 - keep);
    if (r < 0 && errno == EINTR) continue;
    if (r < 0) return -1;
    if (r == 0) break;
    size_t have = keep + (size_t)r;
    for (size_t i = 0; i + ml <= have && !found; i++) found = buf[i] == 't' && memcmp(buf + i, mark, ml) == 0;
    if (found) break;
    keep = have < ml - 1 ? have : ml - 1; /* a marker split between two reads */
    memmove(buf, buf + have - keep, keep);
  }
  return found ? 1 : 0;
}

static bool holds_instrumented_code(const seen_file *f) { return look_for_instrumented_code(f) == 1; }

/* The bytes of that very file, NULL when it cannot be read */
static char *read_seen(const seen_file *f, size_t *len) {
  char *data = f->fd >= 0 && lseek(f->fd, 0, SEEK_SET) == 0 ? (char *)malloc((size_t)f->st.st_size + 1) : NULL;
  size_t got = 0;
  while (data && got < (size_t)f->st.st_size) {
    ssize_t r = read(f->fd, data + got, (size_t)f->st.st_size - got);
    if (r < 0 && errno == EINTR) continue;
    if (r <= 0) {
      free(data);
      return NULL;
    }
    got += (size_t)r;
  }
  if (data) data[got] = '\0';
  *len = got;
  return data;
}

static bool record_seen(const seen_file *f, char kind);

/* The archive -lname (or -l:file) names in the search directories, into path ("" when none): a
   directory with a shared library of that name gives the shared one unless static is set */
/* Whether directory dir has the shared library -lname takes there: libname.so for GNU ld, the
   .tbd / .dylib (and .so) ld64 looks for */
static bool dir_has_shared_lib(const char *dir, const char *name) {
#ifdef __APPLE__
  static const char *const exts[] = { ".tbd", ".dylib", ".so" };
#else
  static const char *const exts[] = { ".so" };
#endif
  for (size_t e = 0; e < sizeof(exts) / sizeof(exts[0]); e++) {
    char so[PATH_MAX];
    struct stat sst;
    int sn = snprintf(so, sizeof(so), "%s/lib%s%s", dir, name, exts[e]);
    if (sn > 0 && (size_t)sn < sizeof(so) && stat(so, &sst) == 0) return true;
  }
  return false;
}

/* dylibs_first: ld64's -search_dylibs_first, a shared library in any directory before an archive
   in any */
static void resolve_link_lib(const char *const *dirs, int nd, const char *name, bool static_only, bool dylibs_first,
                             char *path, size_t cap) {
  path[0] = '\0';
  bool exact = name[0] == ':';
  if (!exact && !static_only && dylibs_first) {
    for (int d = 0; d < nd; d++) {
      if (dir_has_shared_lib(dirs[d], name)) return;
    }
  }
  for (int d = 0; d < nd; d++) {
    if (!exact && !static_only && dir_has_shared_lib(dirs[d], name)) return; /* the shared one */
    char cand[PATH_MAX];
    int cn = exact ? snprintf(cand, sizeof(cand), "%s/%s", dirs[d], name + 1)
                   : snprintf(cand, sizeof(cand), "%s/lib%s.a", dirs[d], name);
    struct stat st;
    if (cn <= 0 || (size_t)cn >= sizeof(cand) || stat(cand, &st) != 0) continue;
    if (archive_file(cand)) snprintf(path, cap, "%s", cand);
    return; /* the first directory that has it decides */
  }
}

/* The link's arguments in order with the linker's own spread out: -Wl,a,b gives a and b,
   -Xlinker a gives a. linker[i] says whether seq[i] came from there */
/* One argument the linker gets; a response file (@file, which GNU ld and ld64 read) gives its
   arguments in its place */
static void push_linker_token(arg_vec *seq, bool *linker, int cap, const char *tok) {
  if (tok[0] == '@' && tok[1]) {
    arg_vec sub = {0};
    char *argv1[1] = { (char *)tok };
    expand_args(1, argv1, &sub, 0);
    if (!(sub.count == 1 && strcmp(sub.items[0], tok) == 0)) { /* read */
      for (int k = 0; k < sub.count && seq->count < cap; k++) {
        linker[seq->count] = true;
        av_push(seq, sub.items[k]);
      }
      av_free(&sub);
      return;
    }
    av_free(&sub);
  }
  if (seq->count < cap) {
    linker[seq->count] = true;
    av_push(seq, tok);
  }
}

/* The linker arguments read (response files included): beyond it the link is not followed, with a
   warning */
#define TMT_LINK_ARGS_CAP 262144

static void flatten_link_args(const arg_vec *args, arg_vec *seq, bool *linker) {
  const int cap = TMT_LINK_ARGS_CAP + 1; /* one lookahead to distinguish an exact fit */
  for (int i = 0; i < args->count && seq->count < cap; i++) {
    const char *a = args->items[i];
    if (strcmp(a, "-Xlinker") == 0 && i + 1 < args->count) {
      push_linker_token(seq, linker, cap, args->items[++i]);
    } else if (strncmp(a, "-Wl,", 4) == 0) {
      const char *p = a + 4;
      while (*p && seq->count < cap) {
        const char *c = strchr(p, ',');
        size_t tl = c ? (size_t)(c - p) : strlen(p);
        char tok[PATH_MAX];
        if (tl < sizeof(tok)) {
          memcpy(tok, p, tl);
          tok[tl] = '\0';
          push_linker_token(seq, linker, cap, tok);
        }
        p += tl;
        if (*p == ',') p++;
      }
    } else {
      linker[seq->count] = false;
      av_push(seq, a);
    }
  }
  static bool warned = false;
  if (seq->count > TMT_LINK_ARGS_CAP) {
    free(seq->items[--seq->count]);
    seq->items[seq->count] = NULL;
    if (warned) return;
    warned = true;
    fprintf(stderr, "[tmt-cc] WARNING: more than %d linker arguments; those after them are not followed "
                    "(objects, archives and the output named there)\n", TMT_LINK_ARGS_CAP);
    /* Multiple links in the same build can exceed the limit concurrently. */
    char path[PATH_MAX];
    int len = snprintf(path, sizeof(path), "%s/link-args-limit", getenv("TMT_WORK_DIR"));
    if (len > 0 && (size_t)len < sizeof(path)) {
      int fd = open(path, O_CREAT | O_EXCL | O_WRONLY, 0600);
      if (fd >= 0) close(fd);
    }
  }
}

/* The objects named to the linker alone (-Wl,obj.o, or in a response file it reads) */
static void collect_linker_objects(const arg_vec *args, arg_vec *out) {
  arg_vec seq = {0};
  bool *linker = (bool *)calloc(TMT_LINK_ARGS_CAP + 1, sizeof(bool));
  if (!linker) return;
  flatten_link_args(args, &seq, linker);
  for (int i = 0; i < seq.count; i++) {
    if (linker[i] && tmt_file_is_object(seq.items[i])) av_push(out, seq.items[i]);
  }
  free(linker);
  av_free(&seq);
}

/* The static archives a link takes: by path (lib.a), or as -lname / -l:file in a -L directory (or
   the working directory), also given to the linker (-Wl,... / -Xlinker), read in order with
   -Bstatic / -Bdynamic, --push-state / --pop-state, and -static for all */
static void collect_link_archives(const arg_vec *args, arg_vec *out) {
  arg_vec seq = {0};
  bool *linker = (bool *)calloc(TMT_LINK_ARGS_CAP + 1, sizeof(bool));
  if (!linker) return;
  flatten_link_args(args, &seq, linker);
  /* The search order the linker sees: the driver puts its own -L directories before the
     arguments it passes through (-Wl, -Xlinker), which keep their order */
  const char *dirs[1024]; /* -L, LIBRARY_PATH and the linker's -L */
  int nd = 0;
  bool all_static = false;
  /* The compiler driver passes LIBRARY_PATH on as -L directories after its own, before the
     arguments it passes through (GCC's %D, clang's AddLinkerInputs) */
  const char *lp_env = getenv("LIBRARY_PATH");
  char *lib_path = lp_env && lp_env[0] ? strdup(lp_env) : NULL;
  for (int pass = 0; pass < 2; pass++) {
    if (pass == 1 && lib_path) {
      /* an empty entry (:vendor, vendor:, a::b) is the working directory, as for the driver */
      for (char *d = lib_path; d && nd < 1023;) {
        char *colon = strchr(d, ':');
        if (colon) *colon = '\0';
        dirs[nd++] = d[0] ? d : ".";
        d = colon ? colon + 1 : NULL;
      }
    }
    for (int i = 0; i < seq.count; i++) {
      const char *a = seq.items[i];
      bool mine = linker[i] == (pass == 1);
      if (strcmp(a, "-L") == 0 && i + 1 < seq.count) {
        if (mine && nd < 1023) dirs[nd++] = seq.items[i + 1];
        i++;
      } else if (strncmp(a, "-L", 2) == 0 && a[2]) {
        if (mine && nd < 1023) dirs[nd++] = a + 2;
      } else if (pass == 0 && !linker[i] && (strcmp(a, "-static") == 0 || strcmp(a, "-static-pie") == 0)) {
        all_static = true;
      }
    }
  }
  dirs[nd++] = ".";
  bool bstatic = false;
  bool dylibs_first = false;
  for (int i = 0; i < seq.count; i++) dylibs_first |= linker[i] && strcmp(seq.items[i], "-search_dylibs_first") == 0;
  bool stack[32];
  int depth = 0;
  char path[PATH_MAX];
  for (int i = 0; i < seq.count; i++) {
    const char *a = seq.items[i];
    if (strcmp(a, "-L") == 0 || (!linker[i] && strcmp(a, "-o") == 0)) {
      i++; /* a directory, or the output */
    } else if (linker[i] && (strcmp(a, "-Bstatic") == 0 || strcmp(a, "-static") == 0 || strcmp(a, "-dn") == 0 ||
                             strcmp(a, "-non_shared") == 0)) {
      bstatic = true;
    } else if (linker[i] && (strcmp(a, "-Bdynamic") == 0 || strcmp(a, "-dy") == 0 || strcmp(a, "-call_shared") == 0)) {
      bstatic = false;
    } else if (linker[i] && strcmp(a, "--push-state") == 0) {
      if (depth < 32) stack[depth] = bstatic;
      depth++;
    } else if (linker[i] && strcmp(a, "--pop-state") == 0) {
      if (depth > 0 && --depth < 32) bstatic = stack[depth];
    } else if (a[0] != '-' && archive_file(a)) {
      av_push(out, a);
    } else if (strncmp(a, "-l", 2) == 0 && (a[2] || i + 1 < seq.count)) {
      const char *name = a[2] ? a + 2 : seq.items[++i];
      resolve_link_lib(dirs, nd, name, all_static || bstatic, dylibs_first, path, sizeof(path));
      if (path[0]) av_push(out, path);
    }
  }
  free(lib_path);
  free(linker);
  av_free(&seq);
}

/* An archive that holds instrumented code was put together by the build from instrumented objects
   (ar runs without tmt-cc): it is recorded like an output. Left in place, it is newer than its
   sources, so the next plain build would link it and miss tmt_rt_* */
static int add_archive_members(const char *workdir, const char *archive, char *ar, size_t alen, tmt_strbuf *manifest, arg_vec *added,
                               int *foreign);

/* Whether an archive holds instrumented objects: the marker, or a member that is an object tmt-cc
   compiled (an LTO archive holds bitcode, where the marker is not spelled out) */
static bool archive_instrumented(const char *workdir, const char *path, int *foreign, seen_file *f) {
  if (!see_file(path, f)) return false;
  bool marked = holds_instrumented_code(f);
  size_t len = 0;
  char *data = read_seen(f, &len);
  int found = add_archive_members(workdir, path, data, len, NULL, NULL, foreign);
  return marked || found > 0;
}

/* An archive that also holds objects the build did not compile (a vendor library it added its own
   to) cannot be made again from the sources: it is recorded to be kept, not removed */
static void record_instrumented_archives(const char *workdir, const arg_vec *archives) {
  for (int i = 0; i < archives->count; i++) {
    seen_file f;
    int foreign = 0;
    if (archive_instrumented(workdir, archives->items[i], &foreign, &f)) (void)record_seen(&f, foreign > 0 ? 'K' : 'O');
    unsee(&f);
  }
}

/* Add a line to the log of outputs (TMT_OUTPUTS_LOG), or nothing. It starts with a newline of its
   own, and ends with a mark (parse_output_record in campaign.c looks for it): half a line that could
   not be undone spoils no other one, and is not taken for a whole one with a shorter path */
static bool append_outputs_log(const char *data, size_t len) {
  const char *log = getenv("TMT_OUTPUTS_LOG");
  int fd = log && log[0] ? open(log, O_WRONLY | O_APPEND | O_NOFOLLOW) : -1;
  if (fd < 0) return false;
  struct stat st;
  bool ok = lock_fd(fd, true) && fstat(fd, &st) == 0;
  struct iovec parts[] = { { .iov_base = "\n", .iov_len = 1 }, { .iov_base = (void *)data, .iov_len = len },
                           { .iov_base = "\t.\n", .iov_len = 3 } };
  if (ok && writev(fd, parts, 3) != (ssize_t)len + 4) {
    ok = false;
    if (ftruncate(fd, st.st_size) != 0) fprintf(stderr, "tmt-cc: cannot undo a partial record in %s\n", log);
  }
  (void)lock_fd(fd, false);
  return close(fd) == 0 && ok;
}

static bool seen_record(const seen_file *f, char kind, tmt_strbuf *line) {
  return sb_appendf(line, "%llu\t%llu\t%lld\t%lld\t%ld\t%c\t%llu\t%llu\t%s", (unsigned long long)f->st.st_dev,
                    (unsigned long long)f->st.st_ino, (long long)f->st.st_size, (long long)TMT_STAT_MTIME(f->st).tv_sec,
                    (long)TMT_STAT_MTIME(f->st).tv_nsec, kind, (unsigned long long)f->dir.st_dev,
                    (unsigned long long)f->dir.st_ino, f->path) == 0;
}

/* O is any output. K keeps mixed archives. S identifies a stale object seen as a link input.
   False when the record could not be written */
static bool record_seen(const seen_file *f, char kind) {
  if (!f->exists || strpbrk(f->path, "\t\n\r")) return false;
  tmt_strbuf line;
  sb_init(&line);
  bool ok = seen_record(f, kind, &line) && append_outputs_log(line.data, line.len);
  sb_free(&line);
  return ok;
}

/* Options of the platform's linker (ld64, or GNU ld and lld) whose value is the next argument, -o aside */
static bool linker_option_takes_value(const char *arg) {
  static const char *const names[] = {
#ifdef __APPLE__
    "map", "e", "u", "install_name", "rpath", "framework", "exported_symbols_list", "order_file",
#else
    "Map", "T", "L", "l", "e", "u", "z", "m", "h", "y", "R", "rpath", "rpath-link", "soname", "entry", "undefined",
    "dynamic-linker", "script", "version-script", "dynamic-list", "defsym", "section-start", "Ttext", "Tdata", "Tbss",
    "wrap", "init", "fini", "plugin", "plugin-opt",
#endif
  };
  if (arg[0] != '-') return false;
  const char *name = arg + (arg[1] == '-' ? 2 : 1);
  for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
    if (strcmp(name, names[i]) == 0) return true;
  }
  return false;
}

/* What a link does to the file that stands at its output, logged for tmtc:
     R  about to link over a program that is not instrumented. With --restore-outputs
        (TMT_SAVED_OUTPUTS) it is first copied there, under the name restore_output (campaign.c)
        looks for
     B  about to link over an instrumented one, an empty file, or the place of a saved program
     C  the link ended, and what it wrote is recorded: it succeeded, or failed without writing there
     F  what the link left is to be undone: it failed part way, or its output could not be recorded
   each with the identity of the file at the path before the link (R, B) or right after it (C, F),
   zeros for none. It is written before the link too: an interrupt stops the wrapper together with the
   linker. With --restore-outputs a file beside the saved program stands for as long as the linker runs: so
   tmtc tells one that was stopped from one that ended, but could not log that (deleting needs no room) */
typedef struct {
  char path[PATH_MAX]; /* the file itself, links resolved; empty when there was none */
  struct stat dir;         /* its directory, before the link */
  out_state before, after; /* around the link */
} link_target;

static bool link_record(const link_target *t, char kind, tmt_strbuf *line) {
  out_state o = kind == 'C' || kind == 'F' ? t->after : t->before;
  if (!o.exists) memset(&o.st, 0, sizeof(o.st));
  return sb_appendf(line, "%llu\t%llu\t%lld\t%lld\t%ld\t%c\t%llu\t%llu\t%s", (unsigned long long)o.st.st_dev,
                    (unsigned long long)o.st.st_ino, (long long)o.st.st_size, (long long)TMT_STAT_MTIME(o.st).tv_sec,
                    (long)TMT_STAT_MTIME(o.st).tv_nsec, kind, (unsigned long long)t->dir.st_dev,
                    (unsigned long long)t->dir.st_ino, t->path) == 0;
}

/* False when the whole record could not be written */
static bool log_link_target(const link_target *t, char kind) {
  if (!t->path[0]) return true;
  tmt_strbuf line;
  sb_init(&line);
  bool ok = link_record(t, kind, &line) && append_outputs_log(line.data, line.len);
  sb_free(&line);
  return ok;
}

/* What a link left, all of it or nothing: the instrumented output, if it is one, and the end of the link.
   Half of it would say something else */
static bool log_link_end(const link_target *t, char kind, const seen_file *instrumented) {
  tmt_strbuf line;
  sb_init(&line);
  bool ok = true;
  if (instrumented && !strpbrk(instrumented->path, "\t\n\r")) {
    ok = seen_record(instrumented, 'O', &line);
    if (t->path[0]) ok = ok && sb_appendf(&line, "\t.\n\n") == 0;
  }
  if (t->path[0]) ok = ok && link_record(t, kind, &line);
  ok = ok && (line.len == 0 || append_outputs_log(line.data, line.len));
  sb_free(&line);
  return ok;
}

/* Where the copy --restore-outputs keeps of the program at path is, false without the option */
static bool saved_output_path(const char *path, char out[PATH_MAX + 80]) {
  const char *dir = getenv("TMT_SAVED_OUTPUTS");
  char key[65];
  if (!dir || !dir[0]) return false;
  tmt_sha256_hex((const uint8_t *)path, strlen(path), key);
  snprintf(out, PATH_MAX + 80, "%s/%s", dir, key);
  return true;
}

/* The path of an output that does not exist (yet), its directory resolved, and links to it followed */
static bool absent_output_path(const char *link_out, char out[PATH_MAX]) {
  char copy[PATH_MAX], dir[PATH_MAX];
  struct stat st;
  if (strlen(link_out) >= sizeof(copy)) return false;
  strcpy(copy, link_out);
  for (int hops = 0; hops <= 64; hops++) {
    char *slash = strrchr(copy, '/');
    const char *name = slash ? slash + 1 : copy;
    if (slash) *slash = '\0';
    if (!realpath(!slash ? "." : copy[0] ? copy : "/", dir)) return false;
    const char *base = strcmp(dir, "/") == 0 ? "" : dir;
    int n = snprintf(out, PATH_MAX, "%s/%s", base, name);
    if (n <= 0 || n >= PATH_MAX) return false;
    if (lstat(out, &st) != 0) return errno == ENOENT;
    char to[PATH_MAX];
    ssize_t len = S_ISLNK(st.st_mode) ? readlink(out, to, sizeof(to) - 1) : -1;
    if (len <= 0) return false;
    to[len] = '\0';
    n = to[0] == '/' ? snprintf(copy, sizeof(copy), "%s", to) : snprintf(copy, sizeof(copy), "%s/%s", base, to);
    if (n <= 0 || (size_t)n >= sizeof(copy)) return false;
  }
  return false;
}

static int refuse_link(link_target *t, const char *why) {
  char clean[PATH_MAX];
  tmt_sanitize_terminal(t->path, clean, sizeof(clean));
  fprintf(stderr, "tmt-cc: --restore-outputs: cannot save %s (%s); not linking over it\n", clean, why);
  t->path[0] = '\0';
  return -1;
}

static bool link_runs(const char *path, bool runs) {
  char saved[PATH_MAX + 80], mark[PATH_MAX + 90];
  if (!path[0] || !saved_output_path(path, saved)) return true;
  snprintf(mark, sizeof(mark), "%s.linking", saved);
  if (!runs) return unlink(mark) == 0;
  int fd = open(mark, O_WRONLY | O_CREAT | O_CLOEXEC, 0600);
  return fd >= 0 && close(fd) == 0;
}

static int begin_link(const char *link_out, link_target *t) {
  char saved[PATH_MAX + 80];
  bool absent = !realpath(link_out, t->path);
  if (absent && !absent_output_path(link_out, t->path)) t->path[0] = '\0';
  if (!t->path[0]) return 0;
  bool restore = saved_output_path(t->path, saved), made = false;
  if (absent && !(restore && access(saved, F_OK) == 0)) { /* else an earlier link deleted the program */
    t->path[0] = '\0';
    return 0;
  }
  seen_file f;
  see_resolved(t->path, &f);
  t->dir = f.dir;
  t->before = (out_state){ .exists = f.exists, .st = f.st };
  if (!absent && !f.exists) { /* moved just now, with its directory or without */
    unsee(&f);
    if (restore) return refuse_link(t, "it is being replaced");
    t->path[0] = '\0';
    return 0;
  }
  bool regular = f.exists && S_ISREG(f.st.st_mode);
  /* An empty file is a placeholder (mktemp), no program */
  bool program = !absent && regular && f.st.st_size > 0 && !holds_instrumented_code(&f);
  bool odd = strpbrk(t->path, "\t\n\r") != NULL;
  if (odd || (f.exists && !regular)) {
    unsee(&f);
    if (odd && program && restore) return refuse_link(t, "its name has a tab or a line break");
    t->path[0] = '\0';
    return 0;
  }
  char kind = program ? 'R' : 'B';
  errno = f.unreadable;
  /* The first one saved is what stood there before the run */
  if (restore && program && f.fd >= 0) made = tmt_copy_open_file(f.fd, AT_FDCWD, saved) == 0;
  int copy_errno = errno;
  unsee(&f);
  errno = copy_errno;
  bool kept = !restore || !program || made || errno == EEXIST;
  if ((!kept || !link_runs(t->path, true) || !log_link_target(t, kind)) && restore) {
    int why = errno;
    (void)link_runs(t->path, false);
    if (made) unlink(saved);
    return refuse_link(t, strerror(why));
  }
  return 0;
}

/* The object a -c compile of src writes: out_path, or the source's name with .o in the working
   directory */
/* The dependency file -MD writes beside an object: its name with the extension replaced by .d
   (build/foo.obj -> build/foo.d) */
static void default_dep_path(const char *obj, char *dep, size_t cap) {
  const char *slash = strrchr(obj, '/');
  const char *dot = strrchr(obj, '.');
  size_t stem = dot && (!slash || dot > slash + 1) ? (size_t)(dot - obj) : strlen(obj);
  snprintf(dep, cap, "%.*s.d", (int)stem, obj);
}

/* With no driver output, GCC 11+ writes a-foo.d while Clang writes foo.d.
   Ask the actual driver for its dry-run command once, including when invoked as cc. */
static bool implicit_dep_prefix(const char *cc) {
  FILE *out = tmpfile();
  if (!out) return false;
  pid_t pid = fork();
  if (pid == 0) {
    if (dup2(fileno(out), STDERR_FILENO) < 0) _exit(127);
    execlp(cc, cc, "-###", "-MMD", "-x", "c", "/dev/null", (char *)NULL);
    _exit(127);
  }
  bool prefix = false;
  if (pid > 0) {
    int status = 0;
    pid_t done;
    do { done = waitpid(pid, &status, 0); } while (done < 0 && errno == EINTR);
    if (done == pid && WIFEXITED(status) && WEXITSTATUS(status) == 0) {
      rewind(out);
      char line[4096];
      while (fgets(line, sizeof(line), out)) {
        if (strstr(line, "a-null.d")) { prefix = true; break; }
      }
    }
  }
  fclose(out);
  return prefix;
}

/* -emit-llvm: a -c writes LLVM bitcode, named foo.bc */
static bool g_emit_llvm = false;

static void plain_object_path(const char *out_path, const char *src, char *obj, size_t cap) {
  if (out_path) {
    snprintf(obj, cap, "%s", out_path);
    return;
  }
  char base_copy[512];
  snprintf(base_copy, sizeof(base_copy), "%s", src);
  char *bn = basename(base_copy);
  size_t bl = strlen(bn);
  const char *dot = strrchr(bn, '.');
  snprintf(obj, cap, "%.*s%s", (int)(dot ? (size_t)(dot - bn) : bl), bn, g_emit_llvm ? ".bc" : ".o");
}

/* An object this build compiled without instrumenting it (a source outside the targets): its
   SHA-256 goes to plain-objs.log, so that an archive holding it is known to be made of the build's
   own objects (and is removed at the end, to be made again) */
static void record_plain_object(const char *workdir, const char *obj);

/* The flags for one input of the command: without -x, then the -x in effect for args[idx] (the
   driver applies each -x to the inputs after it) */
static const char *lang_at(const arg_vec *args, int idx);

static void flags_for_input(const arg_vec *flags, const arg_vec *args, int idx, arg_vec *out) {
  for (int i = 0; i < flags->count; i++) {
    const char *f = flags->items[i];
    if (strcmp(f, "-x") == 0 && i + 1 < flags->count) { i++; continue; }
    if (f[0] == '-' && f[1] == 'x' && f[2]) continue; /* the joined form, -xc */
    av_push(out, f);
  }
  const char *lang = lang_at(args, idx);
  if (lang) {
    av_push(out, "-x");
    av_push(out, lang);
  }
}

/* The flags with only the first -arch pair (libclang parses for one target) */
static void one_arch_flags(const arg_vec *in, arg_vec *out) {
  bool seen = false;
  for (int i = 0; i < in->count; i++) {
    if (strcmp(in->items[i], "-arch") == 0 && i + 1 < in->count) {
      if (!seen) {
        av_push(out, in->items[i]);
        av_push(out, in->items[i + 1]);
      }
      seen = true;
      i++;
      continue;
    }
    av_push(out, in->items[i]);
  }
}

/* A source as the command names it, absolute, its links not followed, and the directory it is named
   in: that is where the compiler looks for its #include "..." files */
static bool named_source(const char *arg, char path[PATH_MAX], char dir[PATH_MAX]) {
  char cwd[PATH_MAX];
  int n = arg[0] == '/' ? snprintf(path, PATH_MAX, "%s", arg)
          : getcwd(cwd, sizeof(cwd)) ? snprintf(path, PATH_MAX, "%s/%s", strcmp(cwd, "/") == 0 ? "" : cwd, arg) : -1;
  if (n <= 0 || n >= PATH_MAX) return false;
  const char *slash = strrchr(path, '/');
  snprintf(dir, PATH_MAX, "%.*s", slash > path ? (int)(slash - path) : 1, path);
  return true;
}

static uint32_t be32_raw(const char *p) {
  const unsigned char *u = (const unsigned char *)p;
  return (uint32_t)u[0] << 24 | (uint32_t)u[1] << 16 | (uint32_t)u[2] << 8 | (uint32_t)u[3];
}

/* The SHA-256 of each slice of a universal Mach-O object (cc -arch arm64 -arch x86_64 -c): an
   archiver (libtool -static, lipo) puts each slice into its own archive, so the members are the
   slices, not the file. Returns the number of slices (0 when it is not one) */
static int object_slice_shas(const char *buf, size_t len, char shas[][65], int cap) {
  if (len < 8) return 0;
  uint32_t magic = be32_raw(buf);
  bool is64 = magic == 0xcafebabfu;
  if (magic != 0xcafebabeu && !is64) return 0;
  uint32_t n = be32_raw(buf + 4);
  size_t entry = is64 ? 32 : 20;
  if (n == 0 || n > (uint32_t)cap || 8 + (size_t)n * entry > len) return 0;
  for (uint32_t i = 0; i < n; i++) {
    const char *e = buf + 8 + (size_t)i * entry;
    uint64_t off = is64 ? ((uint64_t)be32_raw(e + 8) << 32 | be32_raw(e + 12)) : be32_raw(e + 8);
    uint64_t sz = is64 ? ((uint64_t)be32_raw(e + 16) << 32 | be32_raw(e + 20)) : be32_raw(e + 12);
    if (off > len || sz > len - off || sz < 4) return 0;
    uint32_t m = be32_raw(buf + off);
    if (m != 0xcffaedfeu && m != 0xcefaedfeu && m != 0xfeedfacfu && m != 0xfeedfaceu) return 0; /* not Mach-O */
    tmt_sha256_hex((const uint8_t *)buf + off, (size_t)sz, shas[i]);
  }
  return (int)n;
}

static uint64_t current_build_id(const char *workdir) {
  const char *bid_env = getenv("TMT_BUILD_ID");
  uint64_t build_id = bid_env ? strtoull(bid_env, NULL, 16) : tmt_fnv1a64(workdir, strlen(workdir));
  return build_id == 0 ? 1ULL : build_id;
}

/* Whether an argument names a source a -c compile turns into an object: C, preprocessed C,
   assembly, C++, Objective-C */
static bool compile_source_arg(const char *a) {
  static const char *const exts[] = { ".c", ".i", ".s", ".S", ".sx", ".cc", ".cpp", ".cxx", ".c++", ".C", ".ii",
                                      ".m", ".mi", ".mm", ".mii" };
  if (a[0] == '-') return false;
  for (size_t e = 0; e < sizeof(exts) / sizeof(exts[0]); e++) {
    if (has_ext(a, exts[e])) return true;
  }
  return false;
}

/* The -x language in effect for args[idx] (NULL when none is) */
static const char *lang_at(const arg_vec *args, int idx) {
  const char *lang = NULL;
  for (int i = 0; i < idx && i < args->count; i++) {
    const char *a = args->items[i];
    if (strcmp(a, "-x") == 0 && i + 1 < args->count) lang = args->items[++i];
    else if (a[0] == '-' && a[1] == 'x' && a[2]) lang = a + 2;
  }
  return lang && strcmp(lang, "none") != 0 ? lang : NULL;
}

/* The sources a command compiles: by their name (C, assembly, C++, ...), or any input after an
   -x <language>; the values of options (-isystem dir, -o out) are not inputs */
static void collect_compile_sources(const arg_vec *args, arg_vec *srcs) {
  for (int i = 0; i < args->count; i++) {
    const char *a = args->items[i];
    if (a[0] == '-') {
      int value_args = 0;
      (void)tmt_cc_flag_class(a, &value_args);
      bool takes_value = value_args > 0 || strcmp(a, "-x") == 0 || strcmp(a, "-o") == 0 || strcmp(a, "--output") == 0;
      if (takes_value) i++;
      continue;
    }
    if (compile_source_arg(a) || lang_at(args, i)) av_push(srcs, a);
  }
}

/* Preserve include settings scoped to the compiler command by the build. */
static void append_include_environment(arg_vec *flags, const char *name, const char *option) {
  const char *path = getenv(name);
  if (!path || !path[0]) return;
  for (const char *end; path; path = end ? end + 1 : NULL) {
    end = strchr(path, ':');
    size_t len = end ? (size_t)(end - path) : strlen(path);
    char *directory = len ? strndup(path, len) : strdup(".");
    if (!directory) break;
    av_push(flags, option);
    av_push(flags, directory);
    free(directory);
  }
}

/* The files a command writes, as they were before it ran */
typedef struct {
  bool compile_only;
  const char *out_path;
  out_state *before; /* by argument */
} compile_outputs;

static void compile_output_path(const compile_outputs *o, const char *input, char *out, size_t cap) {
  if (o->compile_only) plain_object_path(o->out_path, input, out, cap);
  else snprintf(out, cap, "%s", o->out_path ? o->out_path : "a.out");
}

static void note_compile_outputs(const arg_vec *args, compile_outputs *o) {
  o->before = (out_state *)calloc(args->count ? (size_t)args->count : 1, sizeof(*o->before));
  for (int i = 0; o->before && i < args->count; i++) {
    char path[PATH_MAX];
    if (args->items[i][0] == '-') continue;
    compile_output_path(o, args->items[i], path, sizeof(path));
    o->before[i] = output_state(path);
  }
}

/* Save even out-of-scope C inputs: a header may be the campaign's only target. */
static void record_header_contexts(const char *workdir, uint64_t build_id, const arg_vec *args,
                                   const arg_vec *parse_flags, const compile_outputs *outputs) {
  char cwd[PATH_MAX];
  if (!getcwd(cwd, sizeof(cwd))) return;
  for (int i = 0; i < args->count; i++) {
    const char *arg = args->items[i];
    if (arg[0] == '-') {
      int values = 0;
      (void)tmt_cc_flag_class(arg, &values);
      i += values;
      continue;
    }
    const char *lang = lang_at(args, i);
    char source[PATH_MAX];
    bool cxx = lang ? strcmp(lang, "c++") == 0 :
        has_ext(arg, ".cpp") || has_ext(arg, ".cc") || has_ext(arg, ".cxx") ||
        has_ext(arg, ".C") || has_ext(arg, ".c++");
    if (!cxx && !(lang ? strcmp(lang, "c") == 0 : has_ext(arg, ".c"))) continue;
    char spelled[PATH_MAX], spelled_dir[PATH_MAX];
    if (!realpath(arg, source) || !named_source(arg, spelled, spelled_dir)) continue;
    arg_vec input = {0}, one_arch = {0};
    flags_for_input(parse_flags, args, i, &input);
    one_arch_flags(&input, &one_arch);
    if (cxx && !lang) av_push(&one_arch, "-xc++");
    append_include_environment(&one_arch, "CPATH", "-I");
    append_include_environment(&one_arch, cxx ? "CPLUS_INCLUDE_PATH" : "C_INCLUDE_PATH", "-isystem");
    tmt_header_context_record(workdir, build_id, source, cwd, spelled,
                              (const char *const *)one_arch.items, one_arch.count);
    if (outputs && outputs->before) {
      char output[PATH_MAX];
      compile_output_path(outputs, arg, output, sizeof(output));
      if (output_written(&outputs->before[i], output)) {
        tmt_compile_record_save(source, cwd, spelled, (const char *const *)one_arch.items, one_arch.count, output);
      }
    }
    av_free(&one_arch);
    av_free(&input);
  }
}

/* For a -c compile passed through as it is: the objects it wrote are recorded as the build's own.
   With -o that is the one output whatever the input; otherwise one object per source in the
   working directory (a source after -x <language> whatever its name) */
static void record_plain_compile(const char *workdir, const arg_vec *args, const char *out_path, char *const *argv,
                                 int *rc) {
  arg_vec srcs = {0};
  collect_compile_sources(args, &srcs);
  bool one_output = out_path && out_path[0];
  int n = one_output ? 1 : srcs.count;
  out_state *before = (out_state *)calloc(n > 0 ? (size_t)n : 1, sizeof(out_state));
  arg_vec objs = {0};
  for (int i = 0; before && i < n; i++) {
    char obj[1024];
    if (one_output) snprintf(obj, sizeof(obj), "%s", out_path);
    else plain_object_path(NULL, srcs.items[i], obj, sizeof(obj));
    av_push(&objs, obj);
    before[i] = output_state(obj);
  }
  *rc = run_argv_sync(argv);
  for (int i = 0; before && *rc == 0 && i < objs.count; i++) {
    if (output_written(&before[i], objs.items[i])) record_plain_object(workdir, objs.items[i]);
  }
  free(before);
  av_free(&objs);
  av_free(&srcs);
}

/* A new object at the same path supersedes even an export from an earlier build. */
static void clear_probe_export(const char *workdir, const char *obj) {
  char abs_obj[PATH_MAX], key[65], path[PATH_MAX];
  const char *name = realpath(obj, abs_obj) ? abs_obj : obj;
  tmt_sha256_hex((const uint8_t *)name, strlen(name), key);
  int n = snprintf(path, sizeof(path), "%s/objs/%s.sites.jsonl", workdir, key);
  if (n > 0 && (size_t)n < sizeof(path)) unlink(path);
}

static void record_plain_object(const char *workdir, const char *obj) {
  clear_probe_export(workdir, obj);
  size_t len = 0;
  char *data = tmt_read_file(obj, &len);
  if (!data) return;
  char shas[17][65];
  tmt_sha256_hex((const uint8_t *)data, len, shas[0]);
  int nshas = 1 + object_slice_shas(data, len, shas + 1, 16);
  free(data);
  char path[1024];
  snprintf(path, sizeof(path), "%s/plain-objs.log", workdir);
  int fd = open(path, O_CREAT | O_WRONLY | O_APPEND, 0644);
  if (fd < 0) return;
  /* with the run's build id: a work directory used again keeps the lines of earlier runs */
  tmt_strbuf lines;
  sb_init(&lines);
  for (int i = 0; i < nshas; i++) sb_appendf(&lines, "%016" PRIx64 " %s\n", current_build_id(workdir), shas[i]);
  lock_fd(fd, true);
  ssize_t w = write(fd, lines.data, lines.len);
  (void)w;
  lock_fd(fd, false);
  close(fd);
  sb_free(&lines);
}

static void record_inst_failure(const char *workdir, const char *src_path, const char *reason) {
  char path[1024];
  snprintf(path, sizeof(path), "%s/inst-failures.log", workdir);
  int fd = open(path, O_CREAT | O_WRONLY | O_APPEND, 0644);
  if (fd < 0) return;
  lock_fd(fd, true);
  ssize_t w1 = write(fd, src_path, strlen(src_path));
  ssize_t w2 = write(fd, "\t", 1);
  ssize_t w3 = write(fd, reason, strlen(reason));
  ssize_t w4 = write(fd, "\n", 1);
  (void)w1; (void)w2; (void)w3; (void)w4;
  lock_fd(fd, false);
  close(fd);
}

/* Keeps what the text about to be compiled with probes calls that sends signals, or that it calls nothing:
   tmtc checks the file after the build, which may have changed it by then. False when that cannot be written down */
static bool record_signal_source(const char *workdir, uint64_t build_id, tmt_site_list *sites, const char *rel_src,
                                 const char *src, size_t len) {
  char digest[65];
  tmt_sha256_hex((const uint8_t *)src, len, digest);
  const char *call = tmt_text_signal_call(src, len);
  call = !call ? "-" : call[0] ? call : "?";
  /* assign_site_ids gives two ranges of IDs, one of them maybe empty */
  uint32_t first[2] = { UINT32_MAX, UINT32_MAX }, count[2] = { 0, 0 };
  for (size_t i = 0; i < sites->count; i++) {
    memcpy(sites->items[i].source_sha256, digest, sizeof(digest));
    const uint32_t id = sites->items[i].site_id;
    const int k = id >= TMT_SOURCE_SITE_BASE;
    if (id < first[k]) first[k] = id;
    count[k]++;
  }
  char path[1280], line[1400];
  size_t n = 0;
  for (int k = 0; k < 2; k++) {
    if (!count[k]) continue;
    const int part = snprintf(line + n, sizeof(line) - n, TMT_SIGNAL_RECORD_FMT, build_id, first[k], count[k], call, rel_src);
    if (part < 0 || (size_t)part >= sizeof(line) - n) return false;
    n += (size_t)part;
  }
  snprintf(path, sizeof(path), "%s/" TMT_SIGNAL_SOURCES, workdir);
  int fd = open(path, O_CREAT | O_WRONLY | O_APPEND, 0644);
  if (fd < 0) return false;
  lock_fd(fd, true);
  bool ok = write(fd, line, n) == (ssize_t)n;
  lock_fd(fd, false);
  return close(fd) == 0 && ok;
}

/* Where the sidecar of the object with these bytes is kept, whatever name the build gives it later
   (cc -o b.tmp.o && mv b.tmp.o b.o) and whatever the next compile writes at its first path */
static void content_sidecar_path(const char *workdir, const char *obj_sha, char out[1280]) {
  snprintf(out, 1280, "%s/objs/%s.obj.tsv", workdir, obj_sha);
}

static void write_obj_sidecar(const char *workdir, const char *obj_path, const seen_file *obj, int profile,
                              uint64_t build_id, uint32_t base_id, const tmt_site_list *sites) {
  clear_probe_export(workdir, obj_path);
  char obj_sha[65];
  size_t obj_len = 0;
  char *obj_data = read_seen(obj, &obj_len);
  if (!obj_data) return;
  tmt_sha256_hex((const uint8_t *)obj_data, obj_len, obj_sha);
  char slice_shas[16][65];
  int nslices = object_slice_shas(obj_data, obj_len, slice_shas, 16);
  free(obj_data);

  char abs_obj[PATH_MAX];
  const char *key_path = realpath(obj_path, abs_obj) ? abs_obj : obj_path;
  char key_sha[65];
  tmt_sha256_hex((const uint8_t *)key_path, strlen(key_path), key_sha);

  char dir[1024];
  snprintf(dir, sizeof(dir), "%s/objs", workdir);
  tmt_mkdir_p(dir);

  char sc_path[1280];
  snprintf(sc_path, sizeof(sc_path), "%s/%s.sites.tsv", dir, key_sha);

  tmt_strbuf sb;
  sb_init(&sb);
  sb_appendf(&sb, "OBJ\t%s\t%s\t%u\t%u\t%u\t%u\t%u\n",
             key_path, obj_sha, sites->skipped_macro, sites->skipped_const_ctx,
             sites->skipped_unsupported_type, sites->skipped_side_effect, sites->parse_errors);
  sb_appendf(&sb, "BUILD\t%016" PRIx64 "\n", build_id);
  sb_appendf(&sb, "TU\t%08x\n", base_id); /* the id in the marker the object carries */
  for (int i = 0; i < nslices; i++) sb_appendf(&sb, "SLICE\t%s\n", slice_shas[i]);
  for (size_t i = 0; i < sites->count; i++) {
    const tmt_site *s = &sites->items[i];
    char expr_clean[256];
    tmt_sanitize_terminal(s->expr_text, expr_clean, sizeof(expr_clean));
    sb_appendf(&sb, "SITE2\t%u\t%u\t%u\t%u\t%u\t%u\t%u\t%u\t%u\t%u\t%u\t%u\t%u\t%u\t%u\t%u\t%u\t%u\t%016" PRIx64 "\t%s\t%s\t%s\t%s\t%u\t%u\t%s\t%s\t%s\n",
               s->site_id,
               s->rule, s->dom, s->op,
               s->start_off, s->end_off, s->op_start_off, s->op_end_off,
               s->lhs_start_off, s->lhs_end_off, s->rhs_start_off, s->rhs_end_off,
               s->line, s->col, s->occurrence,
               (unsigned)s->probe_eligible, (unsigned)s->rhs_is_const,
               (unsigned)s->is_unsigned, s->rhs_const_u64,
               s->file, s->enclosing_fn, expr_clean, s->ignore_spec[0] ? s->ignore_spec : "-",
               s->format_min, s->format_max, s->alt_text[0] ? s->alt_text : "-",
               s->skip_reason[0] ? s->skip_reason : "-", s->source_sha256);
  }
  tmt_write_file_atomic(sc_path, sb.data ? sb.data : "", sb.len);
  char content_path[1280];
  content_sidecar_path(workdir, obj_sha, content_path);
  tmt_write_file_atomic(content_path, sb.data ? sb.data : "", sb.len);
  sb_free(&sb);
  append_expected_obj(workdir, key_path);

  /* Export the slots actually assigned to this object, including in compile-only builds. */
  const char *export_mutants = getenv("TMT_EXPORT_MUTANTS");
  if (export_mutants && strcmp(export_mutants, "1") == 0) {
    snprintf(sc_path, sizeof(sc_path), "%s/%s.sites.jsonl", dir, key_sha);
    sb_init(&sb);
    uint64_t bid = current_build_id(workdir);
    tmt_mutant_list expanded = {0};
    for (size_t i = 0; i < sites->count; i++) {
      expanded.count = 0;
      tmt_expand_site_mutants(&sites->items[i], bid, profile, false, false, &expanded);
      for (size_t j = 0; j < expanded.count; j++) {
        tmt_append_mutant_json(&sb, &expanded.items[j]);
        sb_append_str(&sb, "\n");
      }
    }
    tmt_mutant_list_free(&expanded);
    if (tmt_write_file_atomic(sc_path, sb.data ? sb.data : "", sb.len) != 0)
      fprintf(stderr, "tmt-cc: cannot export mutants to %s\n", sc_path);
    sb_free(&sb);
  }
}

/* Resolve compiler executable identity (realpath + size + mtime) without spawning a process */
static void identify_compiler_binary(const char *cc_name, char out[PATH_MAX + 64]) {
  char resolved[PATH_MAX] = {0};
  if (strchr(cc_name, '/') != NULL) {
    if (!realpath(cc_name, resolved)) snprintf(resolved, sizeof(resolved), "%s", cc_name);
  } else {
    const char *path_env = getenv("PATH");
    if (path_env) {
      char path_copy[4096];
      snprintf(path_copy, sizeof(path_copy), "%s", path_env);
      for (char *dir = strtok(path_copy, ":"); dir; dir = strtok(NULL, ":")) {
        char cand[PATH_MAX];
        int n = snprintf(cand, sizeof(cand), "%s/%s", dir, cc_name);
        if (n > 0 && (size_t)n < sizeof(cand) && access(cand, X_OK) == 0) {
          if (!realpath(cand, resolved)) snprintf(resolved, sizeof(resolved), "%s", cand);
          break;
        }
      }
    }
    if (!resolved[0]) snprintf(resolved, sizeof(resolved), "%s", cc_name);
  }
  struct stat cst;
  if (stat(resolved, &cst) == 0) {
    snprintf(out, PATH_MAX + 64, "%s|%lld|%lld", resolved, (long long)cst.st_size, (long long)cst.st_mtime);
  } else {
    snprintf(out, PATH_MAX + 64, "%s|unknown", resolved);
  }
}

/* Build and persistently cache target-ABI runtime archive libtmt_c_rt.a with -fvisibility=hidden */
static int ensure_runtime_archive(const char *real_cc, const char *workdir,
                                  const char *rt_dir, const arg_vec *abi_flags,
                                  char out_archive[1024]) {
  char hdr_src[1024], pal_src[1024], core_src[1024], rt_src[1024];
  snprintf(hdr_src, sizeof(hdr_src), "%s/tmt_c_rt.h", rt_dir);
  snprintf(pal_src, sizeof(pal_src), "%s/pal.h", rt_dir);
  snprintf(core_src, sizeof(core_src), "%s/tmt_c_rt_core.c", rt_dir);
  snprintf(rt_src, sizeof(rt_src), "%s/tmt_c_rt.c", rt_dir);

  char hdr_sha[65] = {0}, pal_sha[65] = {0}, core_sha[65] = {0}, rt_sha[65] = {0};
  bool hashes_ok = (tmt_sha256_file_hex(hdr_src, hdr_sha, NULL) == 0 &&
                    tmt_sha256_file_hex(pal_src, pal_sha, NULL) == 0 &&
                    tmt_sha256_file_hex(core_src, core_sha, NULL) == 0 &&
                    tmt_sha256_file_hex(rt_src, rt_sha, NULL) == 0);

  char cc_ident[PATH_MAX + 64];
  identify_compiler_binary(real_cc, cc_ident);

  const char *env_mac_tgt = getenv("MACOSX_DEPLOYMENT_TARGET");
  const char *env_ios_tgt = getenv("IPHONEOS_DEPLOYMENT_TARGET");
  const char *env_sdkroot = getenv("SDKROOT");
  const char *env_devdir  = getenv("DEVELOPER_DIR");

  tmt_strbuf key;
  sb_init(&key);
  sb_appendf(&key, "v4|%s|%s|%s|%s|%s|%s|%s|%s|%s",
             cc_ident, hdr_sha, pal_sha, core_sha, rt_sha,
             env_mac_tgt ? env_mac_tgt : "",
             env_ios_tgt ? env_ios_tgt : "",
             env_sdkroot ? env_sdkroot : "",
             env_devdir ? env_devdir : "");
  for (int i = 0; i < abi_flags->count; i++) {
    sb_append(&key, "|", 1);
    sb_append_str(&key, abi_flags->items[i]);
  }
  char abi_hex[65];
  tmt_sha256_hex((const uint8_t *)key.data, key.len, abi_hex);
  sb_free(&key);
  abi_hex[24] = '\0';

  /* Prefer persistent cross-run cache dir when runtime hashes succeeded and no override env mutates target */
  const char *env_ccc_override = getenv("CCC_OVERRIDE_OPTIONS");
  char dir[1024];
  dir[0] = '\0';
  if (hashes_ok && (!env_ccc_override || !env_ccc_override[0])) {
    const char *xdg = getenv("XDG_CACHE_HOME");
    const char *home = getenv("HOME");
    if (xdg && xdg[0]) {
      snprintf(dir, sizeof(dir), "%s/targeted-mutation-c/rt/%s", xdg, abi_hex);
    } else if (home && home[0]) {
      snprintf(dir, sizeof(dir), "%s/.cache/targeted-mutation-c/rt/%s", home, abi_hex);
    }
  }
  if (!dir[0] || tmt_mkdir_p(dir) != 0) {
    snprintf(dir, sizeof(dir), "%s/rt/%s", workdir, abi_hex);
    tmt_mkdir_p(dir);
  }
  snprintf(out_archive, 1024, "%s/libtmt_c_rt.a", dir);

  /* Fast lock-free hit check: archive is published atomically via rename() */
  struct stat st;
  if (stat(out_archive, &st) == 0 && st.st_size > 0) {
    return 0;
  }

  char lock_path[1100];
  snprintf(lock_path, sizeof(lock_path), "%s/build.lock", dir);
  int lfd = open(lock_path, O_CREAT | O_RDWR, 0644);
  if (lfd >= 0) lock_fd(lfd, true);

  if (stat(out_archive, &st) == 0 && st.st_size > 0) {
    if (lfd >= 0) { lock_fd(lfd, false); close(lfd); }
    return 0;
  }

  char core_o[1024], rt_o[1024], inc_flag[1100];
  snprintf(core_o, sizeof(core_o), "%s/tmt_c_rt_core.%ld.o", dir, (long)getpid());
  snprintf(rt_o, sizeof(rt_o), "%s/tmt_c_rt.%ld.o", dir, (long)getpid());
  snprintf(inc_flag, sizeof(inc_flag), "-I%s", rt_dir);

  const char *srcs[2] = { core_src, rt_src };
  const char *objs[2] = { core_o, rt_o };
  int rc = 0;
  for (int k = 0; k < 2 && rc == 0; k++) {
    arg_vec cmd = {0};
    av_push(&cmd, real_cc);
    av_push(&cmd, "-std=c11");
    av_push(&cmd, "-O2");
    av_push(&cmd, "-fPIC");
    av_push(&cmd, "-fvisibility=hidden");
    av_push(&cmd, inc_flag);
    for (int i = 0; i < abi_flags->count; i++) av_push(&cmd, abi_flags->items[i]);
    av_push(&cmd, "-c");
    av_push(&cmd, srcs[k]);
    av_push(&cmd, "-o");
    av_push(&cmd, objs[k]);
    rc = run_argv_sync(cmd.items);
    av_free(&cmd);
  }
  if (rc == 0) {
    char tmp_a[1100];
    snprintf(tmp_a, sizeof(tmp_a), "%s.tmp.%ld", out_archive, (long)getpid());
    arg_vec ar = {0};
    av_push(&ar, "ar");
    av_push(&ar, "rcs");
    av_push(&ar, tmp_a);
    av_push(&ar, core_o);
    av_push(&ar, rt_o);
    rc = run_argv_sync(ar.items);
    av_free(&ar);
    if (rc == 0) {
      if (rename(tmp_a, out_archive) != 0) {
        unlink(tmp_a);
        rc = -1;
      }
    } else {
      unlink(tmp_a);
    }
  }
  unlink(core_o);
  unlink(rt_o);
  if (lfd >= 0) { lock_fd(lfd, false); close(lfd); }
  return rc;
}

/* Rewrite temp .c path in generated .d dependency file back to original source path */
/* A path as a Make dependency file spells it (what the compiler writes: \\ before a space or #, $$) */
static void make_escape(const char *path, tmt_strbuf *out) {
  for (const char *p = path; *p; p++) {
    if (*p == ' ' || *p == '#') sb_append(out, "\\", 1);
    if (*p == '$') sb_append(out, "$", 1);
    sb_append(out, p, 1);
  }
}

/* Replaces each "from" in buf with "to" (NULL: removed with the blank before it) */
static void replace_all(tmt_strbuf *buf, const char *from, const char *to) {
  size_t fl = strlen(from);
  if (!buf->data || fl == 0) return;
  tmt_strbuf out;
  sb_init(&out);
  const char *p = buf->data;
  while (*p) {
    const char *hit = strstr(p, from);
    /* a whole token: the next byte ends it, unless "from" holds its end itself (a whole line) */
    while (hit && from[fl - 1] != '\n' && hit[fl] != '\0' && hit[fl] != ' ' && hit[fl] != '\n' &&
           hit[fl] != ':' && hit[fl] != '\t' &&
           !(hit[fl] == '\\' && (hit[fl + 1] == '\n' || hit[fl + 1] == '\r'))) {
      hit = strstr(hit + 1, from);
    }
    if (!hit) {
      sb_append_str(&out, p);
      break;
    }
    size_t keep = (size_t)(hit - p);
    if (!to) {
      while (keep > 0 && (p[keep - 1] == ' ' || p[keep - 1] == '\t')) keep--;
    }
    sb_append(&out, p, keep);
    if (to) sb_append_str(&out, to);
    p = hit + fl;
  }
  sb_free(buf);
  *buf = out;
}

/* The target a preprocessor names after the source (dir/foo.c: foo.o) */
static void source_target(const char *src, tmt_strbuf *out) {
  const char *base = strrchr(src, '/');
  base = base ? base + 1 : src;
  const char *dot = strrchr(base, '.');
  char *stem = strndup(base, dot ? (size_t)(dot - base) : strlen(base));
  if (stem) make_escape(stem, out);
  free(stem);
  sb_append_str(out, ".o");
}

static void replace_source_target(tmt_strbuf *buf, const char *tmp_src, const char *orig_src) {
  tmt_strbuf from, to;
  sb_init(&from);
  sb_init(&to);
  source_target(tmp_src, &from);
  source_target(orig_src, &to);
  replace_all(buf, from.data, to.data);
  sb_free(&from);
  sb_free(&to);
}

/* The headers beside the source were included by full path (include_own_dir_by_path): put them as the
   plain compile names them, after the source as the command gives it (src/foo.c: src/foo.h). A full
   path into this tree would make make take the headers of the original for those of a copy, and see
   nothing to rebuild there. Left alone when the command itself names that directory in full */
static void spell_own_dir_as_given(tmt_strbuf *buf, const char *orig_src, const arg_vec *args) {
  char path[PATH_MAX], dir[PATH_MAX];
  if (!buf->data || orig_src[0] == '/' || !named_source(orig_src, path, dir) || strcmp(dir, "/") == 0) return;
  for (int i = 0; i < args->count; i++) {
    if (strstr(args->items[i], dir)) return;
  }
  const char *slash = strrchr(orig_src, '/');
  char *given = strndup(orig_src, slash ? (size_t)(slash - orig_src) + 1 : 0);
  tmt_strbuf from, to, out;
  sb_init(&from);
  sb_init(&to);
  sb_init(&out);
  make_escape(dir, &from);
  sb_append(&from, "/", 1);
  if (given) make_escape(given, &to);
  for (const char *p = buf->data; given && *p;) {
    bool starts = p == buf->data || strchr(" \t\n", p[-1]);
    if (starts && strncmp(p, from.data, from.len) == 0) {
      if (to.len) sb_append(&out, to.data, to.len);
      p += from.len;
    } else {
      sb_append(&out, p++, 1);
    }
  }
  if (given && out.data) {
    sb_free(buf);
    *buf = out;
  } else {
    sb_free(&out);
  }
  free(given);
  sb_free(&from);
  sb_free(&to);
}

/* The dependency file of an instrumented compile, made what the plain compile writes: the source is
   the original one, and the runtime header (and its -MP rule) is left out, so the next plain build
   does not depend on where tmtc is installed. A target named after what this compile was given is
   put right too: tmp_obj (may be NULL) becomes target, and the name GCC makes of the source for
   -Wp,-MMD (tu_1_2.o) becomes the one it makes of the original (foo.o) */
static void fix_depfile(const char *dep_path_in, const char *tmp_src, const char *orig_src, const char *tmp_obj,
                        const char *target, const char *rt_dir, const arg_vec *args) {
  /* Only a regular file is rewritten: -MF/dev/null keeps the device, and a link keeps pointing at
     its target, which is the file rewritten */
  char resolved[PATH_MAX];
  struct stat st;
  if (!realpath(dep_path_in, resolved) || stat(resolved, &st) != 0 || !S_ISREG(st.st_mode)) return;
  const char *dep_path = resolved;
  size_t len = 0;
  char *raw = tmt_read_file(dep_path, &len);
  if (!raw) return;
  tmt_strbuf buf;
  sb_init(&buf);
  sb_append(&buf, raw, len);
  tmt_strbuf tmp_esc, orig_esc, rt_esc, rt_rule;
  sb_init(&tmp_esc);
  sb_init(&orig_esc);
  sb_init(&rt_esc);
  sb_init(&rt_rule);
  make_escape(tmp_src, &tmp_esc);
  make_escape(orig_src, &orig_esc);
  replace_all(&buf, tmp_esc.data, orig_esc.data);
  spell_own_dir_as_given(&buf, orig_src, args);
  if (tmp_obj) {
    tmt_strbuf from, to;
    sb_init(&from);
    sb_init(&to);
    make_escape(tmp_obj, &from);
    make_escape(target, &to);
    replace_all(&buf, from.data, to.data);
    sb_free(&from);
    sb_free(&to);
  }
  replace_source_target(&buf, tmp_src, orig_src);
  if (rt_dir && rt_dir[0]) {
    char rt_header[PATH_MAX];
    snprintf(rt_header, sizeof(rt_header), "%s/tmt_c_rt.h", rt_dir);
    make_escape(rt_header, &rt_esc);
    sb_append_str(&rt_rule, "\n");
    sb_append_str(&rt_rule, rt_esc.data);
    sb_append_str(&rt_rule, ":\n");
    replace_all(&buf, rt_rule.data, "\n"); /* the phony rule -MP adds */
    replace_all(&buf, rt_esc.data, NULL);
  }
  /* One this compile did not write is left as it is */
  if (buf.len != len || memcmp(buf.data, raw, len) != 0) tmt_write_file_atomic(dep_path, buf.data ? buf.data : "", buf.len);
  free(raw);
  sb_free(&buf);
  sb_free(&tmp_esc);
  sb_free(&orig_esc);
  sb_free(&rt_esc);
  sb_free(&rt_rule);
}

/* Defined and explained in cc_flags.c */
char tmt_cc_dep_option(const char *opt, const char **joined);

/* A command's arguments, taken apart: what it says of dependency files, in whatever form (the
   driver's -MMD -MF f, or -Wp,-MMD,f and -Xpreprocessor for the preprocessor alone), and the rest.
   libclang must get only the rest, as it writes the file too */
typedef struct {
  bool generates;     /* -MD, -MMD: a file beside the compile */
  bool lists;         /* -M, -MM: in place of it */
  bool phony;         /* -MP */
  bool named;         /* a target given to the driver (-MT, -MQ) */
  const char *pp_mode; /* -MD or -MMD when it was given to the preprocessor with the file as its value */
  char file[PATH_MAX]; /* empty when not named */
  arg_vec modes, targets, rest; /* modes, targets: as arguments that say the same again */
} dep_args;

static void dep_args_free(dep_args *d) {
  av_free(&d->modes);
  av_free(&d->targets);
  av_free(&d->rest);
}

static void push_pp_option(arg_vec *out, const char *opt) {
  av_push(out, "-Xpreprocessor");
  av_push(out, opt);
}

/* The option before the one being read, among those handed to the preprocessor: kind as in
   tmt_cc_dep_option, or 'V' for any other that takes a value */
typedef struct {
  char kind;
  char name[4]; /* of a target option */
  const char *mode;
} pp_state;

/* One option handed to the preprocessor; false when it is about dependency files */
static bool keep_pp_option(dep_args *d, pp_state *prev, const char *tok) {
  pp_state was = *prev;
  *prev = (pp_state){0};
  bool optional_file = was.kind == 'G' && (tok[0] != '-' || !tok[1]); /* -MMD,foo.d or -MMD,- */
  if (optional_file || was.kind == 'F') {
    snprintf(d->file, sizeof(d->file), "%s", tok);
    d->pp_mode = was.mode;
    return false;
  }
  if (was.kind == 'T') {
    push_pp_option(&d->targets, was.name);
    push_pp_option(&d->targets, tok);
    return false;
  }
  if (was.kind == 'V') return true;
  const char *joined;
  char kind = tmt_cc_dep_option(tok, &joined);
  switch (kind) {
  case 'G':
    d->generates = true;
    prev->mode = strcmp(tok, "-MD") == 0 || strcmp(tok, "--write-dependencies") == 0 ? "-MD" : "-MMD";
    av_push(&d->modes, prev->mode);
    break;
  case 'L': d->lists = true; break;
  case 'P': d->phony |= strcmp(tok, "-MP") == 0; break;
  case 'F':
    if (joined) snprintf(d->file, sizeof(d->file), "%s", joined);
    break;
  case 'T':
    if (joined) push_pp_option(&d->targets, tok);
    else snprintf(prev->name, sizeof(prev->name), "%s", tok);
    break;
  default:
    if (option_values(tok) > 0) prev->kind = 'V';
    return true;
  }
  if (!joined) prev->kind = kind;
  return false;
}

/* -Wp,a,b,c without its dependency options (nothing when it has no others) */
static void split_wp_arg(dep_args *d, pp_state *prev, const char *arg) {
  tmt_strbuf kept;
  sb_init(&kept);
  for (const char *p = arg + 4; *p;) {
    size_t len = strcspn(p, ",");
    char *tok = strndup(p, len);
    if (tok && keep_pp_option(d, prev, tok)) sb_appendf(&kept, "%s%s", kept.len ? "," : "-Wp,", tok);
    free(tok);
    p += len;
    if (*p == ',') p++;
  }
  if (kept.len) av_push(&d->rest, kept.data);
  sb_free(&kept);
}

static void split_dep_args(const arg_vec *args, dep_args *d) {
  memset(d, 0, sizeof(*d));
  pp_state prev = {0};
  for (int i = 0; i < args->count; i++) {
    const char *a = args->items[i];
    const char *next = i + 1 < args->count ? args->items[i + 1] : NULL;
    const char *joined;
    if (strncmp(a, "-Wp,", 4) == 0) {
      split_wp_arg(d, &prev, a);
      continue;
    }
    if (strcmp(a, "-Xpreprocessor") == 0 && next) {
      if (keep_pp_option(d, &prev, next)) push_pp_option(&d->rest, next);
      i++;
      continue;
    }
    char kind = tmt_cc_dep_option(a, &joined);
    if (kind == 'G') {
      d->generates = true;
      av_push(&d->modes, a);
    } else if (kind == 'L') {
      d->lists = true;
    } else if (kind == 'P') {
      d->phony |= strcmp(a, "-MP") == 0;
    } else if (kind == 'F') {
      if (joined || next) snprintf(d->file, sizeof(d->file), "%s", joined ? joined : next);
      d->pp_mode = NULL;
      if (!joined) i++;
    } else if (kind == 'T') {
      if (joined || next) av_push(&d->targets, a);
      if (!joined && next) av_push(&d->targets, next);
      if (!joined) i++;
      d->named = true;
    } else {
      av_push(&d->rest, a);
      for (int v = option_values(a); v > 0 && i + 1 < args->count; v--) av_push(&d->rest, args->items[++i]);
    }
  }
}

/* Where a dependency file asked for on standard output (-MF -) goes first, to be put right there. No
   comma in it: -Wp, splits at one */
static void stdout_dep_path(const char *workdir, char *path, size_t cap) {
  if (!strchr(workdir, ',')) {
    snprintf(path, cap, "%s/dep-%ld.d", workdir, (long)getpid());
    return;
  }
  snprintf(path, cap, "/tmp/tmt-dep-XXXXXX");
  int fd = mkstemp(path);
  if (fd >= 0) close(fd);
}

/* Adds args[*i] to a command, its dependency file named "-" as path instead. Moves *i past a value */
static void push_dep_to_file(arg_vec *cmd, const arg_vec *args, int *i, const char *path) {
  const char *a = args->items[*i];
  const char *next = *i + 1 < args->count ? args->items[*i + 1] : NULL;
  bool value_is_dash = next && strcmp(next, "-") == 0;
  if ((value_is_dash && strcmp(a, "-MF") == 0) || strcmp(a, "-MF-") == 0) {
    av_push(cmd, "-MF");
    av_push(cmd, path);
    *i += a[3] == '\0';
  } else if (value_is_dash && strcmp(a, "-Xpreprocessor") == 0) { /* only a dependency file is named so */
    push_pp_option(cmd, path);
    ++*i;
  } else if (strncmp(a, "-Wp,", 4) == 0) {
    tmt_strbuf wp;
    sb_init(&wp);
    sb_append_str(&wp, "-Wp");
    for (const char *p = a + 4; *p;) {
      size_t len = strcspn(p, ",");
      if (len == 1 && *p == '-') sb_appendf(&wp, ",%s", path);
      else if (len == 4 && strncmp(p, "-MF-", 4) == 0) sb_appendf(&wp, ",-MF%s", path);
      else sb_appendf(&wp, ",%.*s", (int)len, p);
      p += len;
      if (*p == ',') p++;
    }
    av_push(cmd, wp.data);
    sb_free(&wp);
  } else {
    av_push(cmd, a);
  }
}

/* The dependency file that was to go to standard output */
static void print_dep_file(const char *path) {
  size_t len = 0;
  char *text = tmt_read_file(path, &len);
  if (text) {
    fwrite(text, 1, len, stdout);
    fflush(stdout);
    free(text);
  }
  unlink(path);
}

/* Whether bytes hold the marker every instrumented translation unit carries */
static bool member_has_marker(const char *data, size_t len) {
  static const char part1[] = "tmt-c-", part2[] = "instrumented-tu";
  char mark[32];
  volatile size_t l1 = sizeof(part1) - 1, l2 = sizeof(part2) - 1;
  memcpy(mark, part1, l1);
  memcpy(mark + l1, part2, l2);
  size_t ml = l1 + l2;
  for (size_t i = 0; i + ml <= len; i++) {
    if (data[i] == 't' && memcmp(data + i, mark, ml) == 0) return true;
  }
  return false;
}

/* The sidecars of the objects in a static archive the link takes: each member's bytes are the object
   ar was given, so the sidecar whose OBJ line has the member's SHA-256 is that object's. Reads the
   common ar format (BSD "#1/N" and GNU long names); a thin archive holds no member bytes and is
   left out. Appends each matched sidecar once (added: the sidecar paths already in the manifest) */
static uint32_t be32_at(const char *p) {
  const unsigned char *u = (const unsigned char *)p;
  return ((uint32_t)u[0] << 24) | ((uint32_t)u[1] << 16) | ((uint32_t)u[2] << 8) | (uint32_t)u[3];
}

/* The slices of a universal file whose slices are archives (false when it is not one) */
static bool universal_slices(const char *buf, size_t len, size_t *offs, size_t *sizes, size_t *count) {
  if (len < 8) return false;
  uint32_t magic = be32_at(buf);
  bool is64 = magic == 0xcafebabfu;
  if (magic != 0xcafebabeu && !is64) return false;
  uint32_t n = be32_at(buf + 4);
  size_t entry = is64 ? 32 : 20;
  if (n == 0 || n > 16 || 8 + (size_t)n * entry > len) return false; /* (a Java class has this magic too) */
  for (uint32_t i = 0; i < n; i++) {
    const char *e = buf + 8 + (size_t)i * entry;
    uint64_t off = is64 ? ((uint64_t)be32_at(e + 8) << 32 | be32_at(e + 12)) : be32_at(e + 8);
    uint64_t sz = is64 ? ((uint64_t)be32_at(e + 16) << 32 | be32_at(e + 20)) : be32_at(e + 12);
    if (off > len || sz > len - off || sz < 8 || memcmp(buf + off, "!<arch>\n", 8) != 0) return false;
    offs[i] = (size_t)off;
    sizes[i] = (size_t)sz;
  }
  *count = n;
  return true;
}

/* Whether an archive member is the index the archiver writes (symbol table, long names) */
static bool archive_index_member(const char *hdr, const char *data, size_t clen) {
  if (memcmp(hdr, "#1/", 3) == 0) {
    unsigned long n = strtoul(hdr + 3, NULL, 10);
    const char *name = data - n;
    return n >= 9 && memcmp(name, "__.SYMDEF", 9) == 0;
  }
  (void)clen;
  return memcmp(hdr, "/ ", 2) == 0 || memcmp(hdr, "// ", 3) == 0 || memcmp(hdr, "/SYM64/", 7) == 0 ||
         memcmp(hdr, "__.SYMDEF", 9) == 0;
}

/* ar: the bytes of the archive, freed here (NULL: could not be read).
   foreign (may be NULL): the number of members that hold no instrumented code (a prebuilt object
   the build added its own to) */
/* The output of the link being recorded (NULL: not read); an archive member goes into the manifest
   only when the output holds its marker, so a member the linker left out is not expected to run */
static const char *g_link_out_data = NULL;
static size_t g_link_out_len = 0;

static bool bytes_contain(const char *hay, size_t hl, const char *needle, size_t nl) {
  for (size_t i = 0; nl && i + nl <= hl; i++) {
    if (hay[i] == needle[0] && memcmp(hay + i, needle, nl) == 0) return true;
  }
  return false;
}

/* Whether the link's output took this member: its marker with the TU's site id is there. A member
   whose marker is not spelled out (LLVM bitcode, GCC's slim LTO objects) is taken to be linked */
static bool member_in_link_output(const char *data, size_t len) {
  if (!g_link_out_data) return true;
  static const char part1[] = "tmt-c-", part2[] = "instrumented-tu:";
  char mark[40];
  volatile size_t l1 = sizeof(part1) - 1, l2 = sizeof(part2) - 1;
  memcpy(mark, part1, l1);
  memcpy(mark + l1, part2, l2);
  size_t ml = l1 + l2;
  for (size_t i = 0; i + ml + 8 <= len; i++) {
    if (data[i] == 't' && memcmp(data + i, mark, ml) == 0) {
      /* the 8 hex digits spelled out (GCC's slim LTO objects store the string their own way:
         not compared, taken to be linked) */
      bool spelled = true;
      for (size_t k = 0; k < 8; k++) spelled = spelled && isxdigit((unsigned char)data[i + ml + k]);
      if (!spelled) return true;
      char full[48];
      memcpy(full, data + i, ml + 8);
      return bytes_contain(g_link_out_data, g_link_out_len, full, ml + 8);
    }
  }
  return true;
}

static int add_archive_members(const char *workdir, const char *archive, char *ar, size_t alen, tmt_strbuf *manifest, arg_vec *added,
                               int *foreign) {
  if (foreign) *foreign = 0;
  if (!ar) {
    if (foreign) *foreign = 1; /* not read: what it holds is not known */
    return 0;
  }
  /* The archives inside: the file itself, or the slices of a universal one (lipo / libtool) */
  size_t slice_off[16], slice_len[16], nslices = 0;
  if (alen >= 8 && memcmp(ar, "!<arch>\n", 8) == 0) {
    slice_off[0] = 0;
    slice_len[0] = alen;
    nslices = 1;
  } else if (!universal_slices(ar, alen, slice_off, slice_len, &nslices)) {
    /* members not read here: what else it holds is not known, so it is taken to hold objects the
       build did not compile */
    if (foreign) *foreign = 1;
    free(ar);
    return 0;
  }
  /* The sidecars by the SHA-256 of their object, read once */
  char objs_dir[1024];
  snprintf(objs_dir, sizeof(objs_dir), "%s/objs", workdir);
  DIR *dir = opendir(objs_dir);
  if (!dir) {
    if (foreign) *foreign = 1; /* no member can be told to be the build's */
    free(ar);
    return 0;
  }
  arg_vec sc_paths = {0}, sc_shas = {0};
  struct dirent *de;
  while ((de = readdir(dir)) != NULL) {
    if (!has_ext(de->d_name, ".tsv")) continue;
    char sc_path[1280];
    snprintf(sc_path, sizeof(sc_path), "%s/%s", objs_dir, de->d_name);
    size_t sl = 0;
    char *sc = tmt_read_file(sc_path, &sl);
    if (!sc) continue;
    /* OBJ \t <path> \t <sha> \t ... */
    char *t1 = strncmp(sc, "OBJ\t", 4) == 0 ? strchr(sc + 4, '\t') : NULL;
    if (t1 && strlen(t1 + 1) >= 64) {
      char sha[65];
      memcpy(sha, t1 + 1, 64);
      sha[64] = '\0';
      av_push(&sc_paths, sc_path);
      av_push(&sc_shas, sha);
      /* the slices of a universal object, each a member of its own archive slice */
      for (char *sl_line = strstr(sc, "\nSLICE\t"); sl_line; sl_line = strstr(sl_line + 1, "\nSLICE\t")) {
        if (strlen(sl_line + 7) < 64) break;
        memcpy(sha, sl_line + 7, 64);
        av_push(&sc_paths, sc_path);
        av_push(&sc_shas, sha);
      }
    }
    free(sc);
  }
  closedir(dir);
  char plain_path[1024];
  snprintf(plain_path, sizeof(plain_path), "%s/plain-objs.log", workdir);
  size_t plain_len = 0;
  char *plain_shas = foreign ? tmt_read_file(plain_path, &plain_len) : NULL;
  int found = 0;
  for (size_t sl_i = 0; sl_i < nslices; sl_i++) {
  const char *base = ar + slice_off[sl_i];
  size_t blen = slice_len[sl_i];
  size_t off = 8;
  while (off + 60 <= blen) {
    const char *hdr = base + off;
    char size_txt[11];
    memcpy(size_txt, hdr + 48, 10);
    size_txt[10] = '\0';
    char *end = NULL;
    unsigned long long size = strtoull(size_txt, &end, 10);
    if (end == size_txt || size > blen - off - 60) break;
    const char *data = hdr + 60;
    size_t clen = (size_t)size;
    if (memcmp(hdr, "#1/", 3) == 0) {
      /* BSD: the name is the first N bytes of the member's data */
      unsigned long n = strtoul(hdr + 3, NULL, 10);
      if (n > clen) break;
      data += n;
      clen -= n;
    }
    char sha[65];
    tmt_sha256_hex((const uint8_t *)data, clen, sha);
    bool matched = false;
    for (int i = 0; i < sc_shas.count; i++) {
      if (strcmp(sc_shas.items[i], sha) != 0) continue;
      matched = true;
      if (manifest && !member_in_link_output(data, clen)) break; /* left out by the linker */
      if (!manifest) {
        found++;
        break;
      }
      bool dup = false;
      for (int k = 0; added && k < added->count && !dup; k++) dup = strcmp(added->items[k], sc_paths.items[i]) == 0;
      if (dup) break;
      size_t sl = 0;
      char *sc = tmt_read_file(sc_paths.items[i], &sl);
      if (sc) {
        sb_append(manifest, sc, sl);
        if (added) av_push(added, sc_paths.items[i]);
        found++;
        free(sc);
      }
      break;
    }
    bool marked = !matched && member_has_marker(data, clen);
    char plain_key[100];
    snprintf(plain_key, sizeof(plain_key), "%016" PRIx64 " %s", current_build_id(workdir), sha);
    if (!matched && !marked && foreign && !archive_index_member(hdr, data, clen) &&
        !(plain_shas && strstr(plain_shas, plain_key))) {
      (*foreign)++;
    }
    if (marked && manifest) {
      /* Instrumented, but not the bytes tmt-cc wrote (strip --strip-debug, objcopy): its sites
         cannot be known, so the run is incomplete rather than missing them */
      sb_appendf(manifest, "MISMATCH\t%s (member at %zu)\n", archive, slice_off[sl_i] + off);
      fprintf(stderr, "[tmt-cc] WARNING: %s holds an instrumented object changed after it was compiled "
                      "(stripped?); its mutants cannot be judged\n", archive);
    }
    off += 60 + (size_t)size + ((size_t)size & 1u);
  }
  }
  av_free(&sc_paths);
  av_free(&sc_shas);
  free(plain_shas);
  free(ar);
  return found;
}

/* A marker can also occur in an application's data. Before removing a borrowed
   object, require a real TU constructor symbol, and rule out current-build
   relocatables (for example, cc -r) that have no compile sidecar of their own. */
static bool has_only_old_registration(const char *path, uint64_t build_id) {
  int fds[2];
  if (pipe(fds) != 0) return false;
  pid_t pid = fork();
  if (pid == 0) {
    close(fds[0]);
    if (dup2(fds[1], STDOUT_FILENO) < 0) _exit(127);
    close(fds[1]);
    execlp("nm", "nm", path, (char *)NULL);
    _exit(127);
  }
  close(fds[1]);
  if (pid < 0) {
    close(fds[0]);
    return false;
  }
  FILE *symbols = fdopen(fds[0], "r");
  bool old = false, current = false;
  if (symbols) {
    char *line = NULL;
    size_t cap = 0;
    while (getline(&line, &cap, symbols) >= 0) {
      char *name = strrchr(line, ' ');
      if (!name || name - line < 2 || name[-2] != ' ' || (name[-1] != 't' && name[-1] != 'T')) continue;
      name++;
      if (*name == '_') name++; /* Mach-O */
      static const char prefix[] = "tmt_rt_tu_reg_";
      if (strncmp(name, prefix, sizeof(prefix) - 1) != 0) continue;
      const char *id = name + sizeof(prefix) - 1;
      if (strspn(id, "0123456789abcdefABCDEF") != 16 || id[16] != '\n') continue;
      if (strtoull(id, NULL, 16) == build_id) current = true;
      else old = true;
    }
    free(line);
    bool read_ok = !ferror(symbols);
    fclose(symbols);
    if (!read_ok) old = false;
  } else {
    close(fds[0]);
  }
  int status = 0;
  pid_t waited;
  do {
    waited = waitpid(pid, &status, 0);
  } while (waited < 0 && errno == EINTR);
  return waited == pid && WIFEXITED(status) && WEXITSTATUS(status) == 0 && old && !current;
}

/* The sidecar this build wrote for a linked object, found by the object's content (the build may have
   renamed or copied it), else by its path: *same tells whether it describes these very bytes. NULL
   when there is none; sc_path is where it was read */
static char *linked_object_sidecar(const char *workdir, const char *obj, const char *build_record, char sc_path[1280],
                                   size_t *len, bool *same) {
  char obj_sha[65], key_sha[65];
  bool hashed = tmt_sha256_file_hex(obj, obj_sha, NULL) == 0;
  if (hashed) {
    content_sidecar_path(workdir, obj_sha, sc_path);
    char *sc = tmt_read_file(sc_path, len);
    if (sc && strstr(sc, build_record)) {
      *same = true;
      return sc;
    }
    free(sc);
  }
  tmt_sha256_hex((const uint8_t *)obj, strlen(obj), key_sha);
  snprintf(sc_path, 1280, "%s/objs/%s.sites.tsv", workdir, key_sha);
  char *sc = tmt_read_file(sc_path, len);
  if (!sc || !strstr(sc, build_record)) {
    free(sc);
    return NULL;
  }
  *same = hashed && strstr(sc, obj_sha) != NULL;
  return sc;
}

/* Whether another link of this build (a relocatable one, cc -r) lists the unit with this TU line */
static bool earlier_manifest_lists(const char *mdir, uint64_t build_id, const char *tu_line) {
  char prefix[20];
  snprintf(prefix, sizeof(prefix), "%016" PRIx64 "-", build_id);
  DIR *dir = opendir(mdir);
  bool found = false;
  struct dirent *de;
  while (dir && !found && (de = readdir(dir)) != NULL) {
    if (strncmp(de->d_name, prefix, 17) != 0 || !has_ext(de->d_name, ".tsv")) continue;
    char path[1400];
    snprintf(path, sizeof(path), "%s/%s", mdir, de->d_name);
    size_t len = 0;
    char *text = tmt_read_file(path, &len);
    found = text && strstr(text, tu_line);
    free(text);
  }
  if (dir) closedir(dir);
  return found;
}

static bool bytes_hold(const char *data, size_t len, const char *text, size_t n) {
  for (const char *p = data, *end = data + len; (size_t)(end - p) >= n; p++) {
    p = memchr(p, text[0], (size_t)(end - p) - n + 1);
    if (!p) return false;
    if (memcmp(p, text, n) == 0) return true;
  }
  return false;
}

/* Whether a linked object without the runtime's symbols holds this text: a string of the program's own,
   not the marker of an instrumented unit */
static bool plain_object_spells(const arg_vec *objs, const char *text, size_t n) {
  bool found = false;
  for (int i = 0; i < objs->count && !found; i++) {
    size_t len = 0;
    char *data = tmt_read_file(objs->items[i], &len);
    found = data && bytes_hold(data, len, text, n) && !bytes_hold(data, len, "tmt_rt_", 7);
    free(data);
  }
  return found;
}

/* Every instrumented unit the program holds must be in a manifest: one that is not (an object changed
   after it was compiled, or linked by a tool tmt-cc does not see) would drop its mutants in silence.
   Each is added as a mismatch, which leaves the run incomplete */
static void check_linked_units(const char *mdir, uint64_t build_id, const char *program, const arg_vec *objs,
                               const char *out, size_t len, tmt_strbuf *manifest) {
  static const char part1[] = "tmt-c-", part2[] = "instrumented-tu:"; /* as in member_in_link_output */
  char mark[40];
  volatile size_t l1 = sizeof(part1) - 1, l2 = sizeof(part2) - 1;
  memcpy(mark, part1, l1);
  memcpy(mark + l1, part2, l2);
  size_t ml = l1 + l2;
  size_t missing = 0;
  for (const char *p = out, *end = out + len; p && (size_t)(end - p) >= ml + 8; p++) {
    p = memchr(p, 't', (size_t)(end - p) - ml - 8 + 1);
    if (!p) break;
    if (memcmp(p, mark, ml) != 0) continue;
    bool spelled = true;
    for (size_t k = 0; k < 8; k++) spelled = spelled && isxdigit((unsigned char)p[ml + k]);
    if (!spelled) continue;
    char tu_line[20];
    snprintf(tu_line, sizeof(tu_line), "\nTU\t%.8s\n", p + ml);
    if ((manifest->data && strstr(manifest->data, tu_line)) || earlier_manifest_lists(mdir, build_id, tu_line)) continue;
    if (plain_object_spells(objs, p, ml + 8)) continue;
    /* once for each unit, whatever the number of slices or copies of the marker */
    char line[80];
    snprintf(line, sizeof(line), "MISMATCH\tunit %.8s", p + ml);
    if (manifest->data && strstr(manifest->data, line)) continue;
    sb_appendf(manifest, "%s of %s has no record\n", line, program);
    missing++;
  }
  if (missing > 0) {
    fprintf(stderr, "[tmt-cc] WARNING: %s holds %zu instrumented unit(s) whose mutants are not known (an object changed "
                    "after it was compiled, or left by an earlier run?)\n", program, missing);
  }
}

/* Finalize link-time manifest from verified .o sidecars, and those of the objects in the static
   archives the link takes */
/* Returns the number of instrumented objects (with a matching sidecar) linked */
static int finalize_link_manifest(const char *workdir, uint64_t build_id,
                                  const arg_vec *linked_objs, const arg_vec *archives, const char *out_bin,
                                  const seen_file *made) {
  char mdir[1024];
  snprintf(mdir, sizeof(mdir), "%s/manifests", workdir);
  tmt_mkdir_p(mdir);

  tmt_strbuf manifest;
  sb_init(&manifest);
  sb_appendf(&manifest, "MANIFEST\t%016" PRIx64 "\t%s\n", build_id, out_bin ? out_bin : "a.out");

  int mismatched = 0, instrumented = 0;
  char build_record[32];
  snprintf(build_record, sizeof(build_record), "\nBUILD\t%016" PRIx64 "\n", build_id);
  arg_vec added = {0};
  for (int i = 0; i < linked_objs->count; i++) {
    char abs_obj[PATH_MAX];
    const char *key_path = realpath(linked_objs->items[i], abs_obj) ? abs_obj : linked_objs->items[i];
    char sc_path[1280];
    size_t slen = 0;
    bool same = false;
    char *sc = linked_object_sidecar(workdir, key_path, build_record, sc_path, &slen, &same);
    if (!sc) {
      seen_file f;
      if (getenv("TMT_OUTPUTS_LOG") && see_file(key_path, &f)) {
        if (holds_instrumented_code(&f) && has_only_old_registration(key_path, build_id)) {
          (void)record_seen(&f, 'S');
          sb_appendf(&manifest, "MISMATCH\t%s (stale instrumented object)\n", key_path);
        }
        unsee(&f);
      }
      continue;
    }

    if (same) {
      sb_append(&manifest, sc, slen);
      av_push(&added, sc_path);
      instrumented++;
    } else {
      mismatched++;
      sb_appendf(&manifest, "MISMATCH\t%s\n", key_path);
    }
    free(sc);
  }
  if (mismatched > 0) {
    fprintf(stderr, "[tmt-cc] WARNING: %d linked object(s) differed from instrumented sidecar\n", mismatched);
  }
  size_t out_len = 0;
  char *out_data = read_seen(made, &out_len);
  g_link_out_data = out_data;
  g_link_out_len = out_len;
  for (int i = 0; archives && i < archives->count; i++) {
    size_t len = 0;
    char *data = tmt_read_file(archives->items[i], &len);
    instrumented += add_archive_members(workdir, archives->items[i], data, len, &manifest, &added, NULL);
  }
  g_link_out_data = NULL;
  g_link_out_len = 0;
  if (out_data) check_linked_units(mdir, build_id, out_bin ? out_bin : "a.out", linked_objs, out_data, out_len, &manifest);
  free(out_data);
  av_free(&added);

  /* Keyed by where the binary lands: `-o app` run in two directories is two binaries */
  char out_sha[65];
  const char *ob = out_bin ? out_bin : "a.out";
  char cwd[PATH_MAX];
  tmt_strbuf out_key;
  sb_init(&out_key);
  if (ob[0] != '/' && getcwd(cwd, sizeof(cwd))) sb_appendf(&out_key, "%s/", cwd);
  sb_append_str(&out_key, ob);
  tmt_sha256_hex((const uint8_t *)out_key.data, out_key.len, out_sha);
  sb_free(&out_key);
  char mpath[1280];
  snprintf(mpath, sizeof(mpath), "%s/%016" PRIx64 "-%.8s.tsv", mdir, build_id, out_sha);
  tmt_write_file_atomic(mpath, manifest.data ? manifest.data : "", manifest.len);
  sb_free(&manifest);
  return instrumented;
}

static void append_extra_parse_args(arg_vec *parse_args);

/* Where an instrumented unit is written. With -save-temps the compiler names the files it keeps after
   its input: the unit then has the source's own name, in a directory of its own */
static void instrumented_source_path(const char *inst_dir, uint32_t base_id, const char *src, bool save_temps,
                                     char out[1280]) {
  if (!save_temps) {
    snprintf(out, 1280, "%s/tu_%ld_%u.c", inst_dir, (long)getpid(), base_id);
    return;
  }
  const char *slash = strrchr(src, '/');
  int n = snprintf(out, 1280, "%s/tu_%ld_%u", inst_dir, (long)getpid(), base_id);
  tmt_mkdir_p(out);
  if (n > 0 && n < 1280) snprintf(out + n, 1280 - (size_t)n, "/%s", slash ? slash + 1 : src);
}

static bool keeps_temps(const arg_vec *args) {
  for (int i = 0; i < args->count; i++) {
    const char *a = args->items[i];
    if (strncmp(a, "-save-temps", 11) == 0 || strncmp(a, "--save-temps", 12) == 0) return true;
    i += option_values(a);
  }
  return false;
}

/* Instrumentation that failed for a source ("<file>", "<reason>" pairs). It counts only if the plain
   command then compiles the source: a probe meant to fail (./configure asking whether a header exists)
   leaves no object, and no mutant is lost */
static arg_vec g_failures;

static void note_failure(const char *rel_src, const char *reason) {
  av_push(&g_failures, rel_src);
  av_push(&g_failures, reason);
}

static void note_compile_failure(const char *rel_src, const char *first_err) {
  char reason[640];
  if (first_err[0]) snprintf(reason, sizeof(reason), "instrumented-compile-failed: %s", first_err);
  else snprintf(reason, sizeof(reason), "instrumented-compile-failed");
  note_failure(rel_src, reason);
}

static void record_failures(const char *workdir, bool plain_compiled) {
  for (int i = 0; plain_compiled && i + 1 < g_failures.count; i += 2) {
    record_inst_failure(workdir, g_failures.items[i], g_failures.items[i + 1]);
  }
  av_free(&g_failures);
}

static bool names_include_path(const arg_vec *flags) {
  static const char *const k_options[] = { "-I", "-iquote", "-isystem", "-idirafter", "-include", "-F", "--include" };
  for (int i = 0; i < flags->count; i++) {
    for (size_t k = 0; k < sizeof(k_options) / sizeof(k_options[0]); k++) {
      if (strncmp(flags->items[i], k_options[k], strlen(k_options[k])) == 0) return true;
    }
  }
  return false;
}

/* libclang arguments: the command's flags, then --parse-arg. The source is parsed under its own name,
   which finds the headers beside it. Its directory is given as well only when no other one is searched:
   before a -I directory it would decide which file a header there includes */
static void build_parse_args(arg_vec *out, const char *input, const arg_vec *flags) {
  if (!names_include_path(flags)) {
    char dir[PATH_MAX];
    snprintf(dir, sizeof(dir), "%s", input);
    av_push(out, "-iquote");
    av_push(out, dirname(dir));
  }
  for (int i = 0; i < flags->count; i++) av_push(out, flags->items[i]);
  append_extra_parse_args(out);
}

/* The flag a driver diagnostic names as unknown or unsupported ("error: unknown argument: '-x'",
   "error: unknown argument '-x'; did you mean ...", "error: unsupported option '-x' for target ..."),
   copied into out; false for any other diagnostic. Driver diagnostics carry no source location, so
   an #error in the source with the same words ("f.c:3:2: error: unknown argument ...") is not one. */
static bool rejected_flag_in_diag(const char *diag, char *out, size_t cap) {
  static const char *const k_markers[] = { "error: unknown argument: '", "error: unknown argument '",
                                           "error: unsupported option '" };
  for (size_t i = 0; i < sizeof(k_markers) / sizeof(k_markers[0]); i++) {
    size_t ml = strlen(k_markers[i]);
    if (strncmp(diag, k_markers[i], ml) != 0) continue;
    const char *p = diag + ml;
    const char *q = strchr(p, '\'');
    if (!q || q == p || (size_t)(q - p) >= cap) return false;
    memcpy(out, p, (size_t)(q - p));
    out[q - p] = '\0';
    return true;
  }
  return false;
}

bool tmt_cc_flag_rejected(const tmt_site_list *sites, const char *flag) {
  char rejected[TMT_SCAN_DIAG_LEN];
  for (uint32_t i = 0; i < sites->parse_diag_count && i < TMT_SCAN_DIAG_MAX; i++) {
    if (rejected_flag_in_diag(sites->parse_diags[i], rejected, sizeof(rejected)) && strcmp(flag, rejected) == 0) return true;
  }
  return false;
}

/* flags without those libclang rejected in this scan (never the value of a flag, such as a -I
   directory spelled like one); false when none of them was dropped */
static bool drop_rejected_flags(const arg_vec *flags, const tmt_site_list *sites, arg_vec *out) {
  bool dropped = false;
  for (int i = 0; i < flags->count; i++) {
    int nval = 0;
    (void)tmt_cc_flag_class(flags->items[i], &nval);
    if (tmt_cc_flag_rejected(sites, flags->items[i])) {
      dropped = true;
      continue;
    }
    av_push(out, flags->items[i]);
    for (int v = 0; v < nval && i + 1 < flags->count; v++) av_push(out, flags->items[++i]);
  }
  return dropped;
}

/* Scan again with flags; keep that result when it parses where the kept one did not, or with
   fewer errors */
static void rescan_if_better(const char *input, const char *rel_src,
                             const arg_vec *flags, const tmt_scan_opts *sopts, int *rc,
                             tmt_site_list *sites, arg_vec *used) {
  arg_vec retry = {0};
  build_parse_args(&retry, input, flags);
  tmt_site_list alt;
  int alt_rc = tmt_ast_scan_file(input, rel_src, (const char *const *)retry.items, retry.count, sopts, &alt);
  if (alt_rc == 0 && (*rc != 0 || alt.parse_errors < sites->parse_errors)) {
    tmt_site_list_free(sites);
    *sites = alt;
    *rc = 0;
    arg_vec swap = *used;
    *used = retry;
    retry = swap;
  } else {
    tmt_site_list_free(&alt);
  }
  av_free(&retry);
}

/* Scan with every flag that can affect parsing. A flag libclang does not know (GCC-only options
   such as -fconserve-stack) makes it report errors. On errors the source is scanned again first
   without the flags libclang named, which keeps everything else that selects code (-O2 defines
   __OPTIMIZE__), and then, if errors remain, with the narrower pre-0.4 set. The result with the
   fewest errors is kept, and the scan record names its arguments.
   input: the source as the command names it (named_source); abs_src, links resolved, is what the
   record goes by. */
static int scan_source_one_arch(const char *workdir, uint64_t build_id, const char *abs_src, const char *rel_src,
                                const char *input, const arg_vec *full, const arg_vec *narrow,
                                const tmt_scan_opts *sopts, tmt_site_list *sites);

/* libclang parses for one target: a universal compile (-arch arm64 -arch x86_64) is parsed for its
   first; the instrumented compile still builds every slice from the same text */
static int scan_source(const char *workdir, uint64_t build_id, const char *abs_src, const char *rel_src,
                       const char *input, const arg_vec *full, const arg_vec *narrow,
                       const tmt_scan_opts *sopts, tmt_site_list *sites) {
  arg_vec one_full = {0}, one_narrow = {0};
  one_arch_flags(full, &one_full);
  one_arch_flags(narrow, &one_narrow);
  int rc = scan_source_one_arch(workdir, build_id, abs_src, rel_src, input, &one_full, &one_narrow, sopts,
                                sites);
  av_free(&one_full);
  av_free(&one_narrow);
  return rc;
}

static int scan_source_one_arch(const char *workdir, uint64_t build_id, const char *abs_src, const char *rel_src,
                                const char *input, const arg_vec *full, const arg_vec *narrow,
                                const tmt_scan_opts *sopts, tmt_site_list *sites) {
  arg_vec used = {0};
  build_parse_args(&used, input, full);
  int rc = tmt_ast_scan_file(input, rel_src, (const char *const *)used.items, used.count, sopts, sites);
  /* Only the first TMT_SCAN_DIAG_MAX diagnostics are kept, so drop rejected flags in rounds */
  arg_vec kept = {0};
  for (int i = 0; i < full->count; i++) av_push(&kept, full->items[i]);
  for (int round = 0; round < 32 && rc == 0 && sites->parse_errors > 0; round++) {
    arg_vec pruned = {0};
    if (!drop_rejected_flags(&kept, sites, &pruned)) {
      av_free(&pruned);
      break;
    }
    uint32_t before = sites->parse_errors;
    rescan_if_better(input, rel_src, &pruned, sopts, &rc, sites, &used);
    bool improved = sites->parse_errors < before;
    av_free(&kept);
    kept = pruned;
    if (!improved) break;
  }
  av_free(&kept);
  if ((rc != 0 || sites->parse_errors > 0) && narrow->count < full->count) {
    rescan_if_better(input, rel_src, narrow, sopts, &rc, sites, &used);
  }
  if (rc == 0) {
    tmt_scan_record_write(workdir, build_id, abs_src, rel_src, sites,
                          (const char *const *)used.items, used.count);
  }
  av_free(&used);
  return rc;
}

/* Extra libclang-only arguments from --parse-arg (the real compiler never receives them) */
/* The campaign's --parse-arg values (the "P" lines of TMT_TARGETS_FILE), put last */
static arg_vec g_extra_parse_args;

static void append_extra_parse_args(arg_vec *parse_args) {
  for (int i = 0; i < g_extra_parse_args.count; i++) av_push(parse_args, g_extra_parse_args.items[i]);
}

/* The campaign's targets (TMT_TARGETS_FILE): include and exclude patterns, joined with ':' as
   path_in_scope reads them, and line ranges */
typedef struct {
  char *inc;
  char *exc;
  tmt_line_range *lrs;
  int nlr;
  wanted_rules rules;
} cc_targets;

static void targets_free(cc_targets *t) {
  av_free(&g_extra_parse_args);
  free(t->inc);
  free(t->exc);
  free(t->lrs);
  memset(t, 0, sizeof(*t));
}

static int load_targets(cc_targets *t) {
  memset(t, 0, sizeof(*t));
  const char *path = getenv("TMT_TARGETS_FILE");
  if (!path || !path[0]) return 0;
  size_t len = 0;
  char *buf = tmt_read_file(path, &len);
  if (!buf) return -1;
  tmt_strbuf inc, exc;
  sb_init(&inc);
  sb_init(&exc);
  int cap = 0, rc = 0;
  for (char *line = buf, *nl; line && *line; line = nl ? nl + 1 : NULL) {
    nl = strchr(line, '\n');
    if (nl) *nl = '\0';
    if ((line[0] == 'I' || line[0] == 'E') && line[1] == '\t') {
      tmt_strbuf *sb = line[0] == 'I' ? &inc : &exc;
      if ((sb->len && sb_appendf(sb, ":") != 0) || sb_appendf(sb, "%s", line + 2) != 0) rc = -1;
    } else if (line[0] == 'P' && line[1] == '\t') {
      av_push(&g_extra_parse_args, line + 2);
    } else if ((line[0] == 'R' || line[0] == 'X') && line[1] == '\t') {
      uint32_t rule = tmt_rule_from_name(line + 2);
      if (!rule) { rc = -1; break; }
      if (line[0] == 'R') t->rules.any_only = t->rules.only[rule] = true;
      else t->rules.except[rule] = true;
    } else if (line[0] == 'L' && line[1] == '\t') {
      /* "<first>\t<last>\t<path>", the path taken as written (sscanf's "\t" would eat its
         leading blanks) */
      char *end = NULL;
      unsigned long first = strtoul(line + 2, &end, 10);
      if (end == line + 2 || *end != '\t') { rc = -1; break; }
      char *p2 = end + 1;
      unsigned long last = strtoul(p2, &end, 10);
      if (end == p2 || *end != '\t' || first > UINT32_MAX || last > UINT32_MAX) { rc = -1; break; }
      int off = (int)(end + 1 - (line + 2));
      if (t->nlr == cap) {
        int ncap = cap ? cap * 2 : 32;
        tmt_line_range *grown = (tmt_line_range *)realloc(t->lrs, (size_t)ncap * sizeof(*grown));
        if (!grown) { rc = -1; break; }
        t->lrs = grown;
        cap = ncap;
      }
      tmt_line_range *r = &t->lrs[t->nlr++];
      snprintf(r->path, sizeof(r->path), "%s", line + 2 + off);
      r->first = (uint32_t)first;
      r->last = (uint32_t)last;
    }
  }
  free(buf);
  t->inc = inc.data;
  t->exc = exc.data;
  if (rc != 0) targets_free(t);
  return rc;
}

static bool path_under(const char *path, const char *root) {
  size_t n = strlen(root);
  while (n > 0 && root[n - 1] == '/') n--;
  return strncmp(path, root, n) == 0 && (path[n] == '/' || path[n] == '\0');
}

/* Whether a command turns its sources into something the build can use: not a dependency list, a
   check, or a question to the driver */
static bool command_compiles(const dep_args *d) {
  if (d->lists) return false;
  for (int i = 0; i < d->rest.count; i++) {
    const char *a = d->rest.items[i];
    if (strcmp(a, "-fsyntax-only") == 0 || strcmp(a, "-###") == 0 || strcmp(a, "--version") == 0 ||
        strcmp(a, "-dumpversion") == 0 || strncmp(a, "-print-", 7) == 0) return false;
    i += option_values(a);
  }
  return true;
}

/* Where a build replayed in a copy of the project may write, and what it is judged by. All resolved
   paths; empty when not given */
typedef struct {
  char orig[PATH_MAX];   /* the project the copy was made of */
  char copy[PATH_MAX];   /* the project inside the copy */
  char out[PATH_MAX];    /* the directory made for this copy, which holds it: ../out lies in it as well */
  char tmp[PATH_MAX];    /* the TMPDIR of the build */
  char target[PATH_MAX]; /* the mutated source, in the project (none in the check of the copy) */
} replay_roots;

static void replay_root(const char *name, char out[PATH_MAX]) {
  const char *v = getenv(name);
  if (!v || !v[0] || !realpath(v, out)) out[0] = '\0';
}

/* An output (which may not exist yet) outside the copy and the build's TMPDIR: the user's own build
   directory, or one that every other replay writes as well. With --shared-tmpdir the project itself can
   lie below TMPDIR: it stays refused. A TMPDIR inside the project takes outputs */
static bool output_path_is_foreign(const char *path, const replay_roots *r) {
  if (!path || !path[0] || strcmp(path, "-") == 0 || strncmp(path, "/dev/", 5) == 0 || !r->out[0]) return false;
  char resolved[PATH_MAX];
  if (!realpath(path, resolved)) {
    char parent[PATH_MAX];
    snprintf(parent, sizeof(parent), "%s", path);
    if (!realpath(dirname(parent), resolved)) return false; /* no such directory: the compiler says so */
  }
  if (path_under(resolved, r->out)) return false;
  if (!r->tmp[0] || !path_under(resolved, r->tmp)) return true;
  /* path_under holds for equal paths too: a TMPDIR that is the project itself is refused as well */
  return r->orig[0] && path_under(r->orig, r->tmp) && path_under(resolved, r->orig);
}

/* The copy stands alone in a directory of its own, so an output directory beside the project (../out)
   does not exist beside the copy. It is made there, empty, when the project has one */
static void make_directory_beside_copy(const char *path, const replay_roots *r) {
  char parent[PATH_MAX], at[PATH_MAX], real_at[PATH_MAX], beside[PATH_MAX];
  if (!path || !path[0] || !r->out[0] || !r->orig[0]) return;
  snprintf(at, sizeof(at), "%s", path);
  snprintf(parent, sizeof(parent), "%s", dirname(at));
  if (access(parent, F_OK) == 0) return;
  size_t kept = strlen(parent); /* of parent: the part that exists */
  do {
    while (kept > 0 && parent[kept - 1] != '/') kept--;
    while (kept > 1 && parent[kept - 1] == '/') kept--;
    snprintf(at, sizeof(at), "%.*s", kept ? (int)kept : 1, kept ? parent : ".");
  } while (kept > 1 && access(at, F_OK) != 0);
  if (!realpath(at, real_at) || !path_under(real_at, r->out)) return;
  size_t depth = 0;
  if (r->copy[0] && path_under(r->copy, r->out)) {
    for (const char *p = r->copy + strlen(r->out); *p; p++)
      if (*p == '/') depth++;
  }
  if (!depth) depth = 1;
  size_t orig_len = strlen(r->orig);
  for (size_t i = 0; i < depth && orig_len; i++) {
    while (orig_len && r->orig[orig_len - 1] != '/') orig_len--;
    if (orig_len) orig_len--;
  }
  int n = snprintf(beside, sizeof(beside), "%.*s%s/%s", (int)orig_len, r->orig, real_at + strlen(r->out),
                   parent + (kept ? kept : 0));
  struct stat st;
  if (n > 0 && (size_t)n < sizeof(beside) && stat(beside, &st) == 0 && S_ISDIR(st.st_mode)) (void)tmt_mkdir_p(parent);
}

/* True when the output is refused, with the line that tells tmtc */
static bool refuse_output(const char *path, const char *what, const replay_roots *r, tmt_strbuf *lines) {
  make_directory_beside_copy(path, r);
  if (!output_path_is_foreign(path, r)) return false;
  char clean[PATH_MAX];
  tmt_sanitize_terminal(path, clean, sizeof(clean));
  fprintf(stderr, "tmt-cc: refused: this build runs in a copy of the project, but it writes %s %s outside the copy. "
                  "Name outputs relative to the build directory, not by absolute path\n", what, clean);
  sb_appendf(lines, "FOREIGN_OUT\t%s\n", clean);
  return true;
}

/* The files a command names for writing: -o, -MJ, the dependency file, the linker's -o and map, and,
   when it names no output, the directory it runs in. False when one of them is refused */
static bool replay_outputs_allowed(const arg_vec *raw, const dep_args *deps, bool compiles, const replay_roots *r,
                                   tmt_strbuf *lines) {
  bool allowed = true, named = false;
  const arg_vec *rest = &deps->rest;
  for (int i = 0; i < rest->count; i++) {
    const char *a = rest->items[i];
    const char *next = i + 1 < rest->count ? rest->items[i + 1] : NULL;
    if (strcmp(a, "-o") == 0 || strcmp(a, "--output") == 0) {
      named = true;
      allowed &= !refuse_output(next, "the output", r, lines);
    } else if (strcmp(a, "-MJ") == 0 || strcmp(a, "--serialize-diagnostics") == 0) {
      allowed &= !refuse_output(next, "the file", r, lines);
    } else if (strncmp(a, "--output=", 9) == 0) {
      named = true;
      allowed &= !refuse_output(a + 9, "the output", r, lines);
    } else if (a[0] == '-' && a[1] == 'o' && a[2] != '\0' && strcmp(a, "-object") != 0 &&
               strncmp(a, "-objcmt-", 8) != 0 && strncmp(a, "-object-file-name", 17) != 0) {
      named = true;
      allowed &= !refuse_output(a + 2, "the output", r, lines);
    } else if (strcmp(a, "-E") == 0) {
      named = true; /* standard output */
    }
    i += option_values(a);
  }
  /* The linker's own options, as the driver hands them on: -Wl,a,b and -Xlinker a */
  arg_vec seq = {0};
  bool *linker = (bool *)calloc(TMT_LINK_ARGS_CAP + 1, sizeof(bool));
  if (linker) flatten_link_args(raw, &seq, linker);
  for (int t = 0; linker && t < seq.count; t++) {
    if (!linker[t]) continue;
    const char *tk = seq.items[t];
    const char *next = t + 1 < seq.count && linker[t + 1] ? seq.items[t + 1] : NULL;
    if (strcmp(tk, "-o") == 0 || strcmp(tk, "--output") == 0) allowed &= !refuse_output(next, "the linker output", r, lines);
    else if (strncmp(tk, "--output=", 9) == 0) allowed &= !refuse_output(tk + 9, "the linker output", r, lines);
    else if (strcmp(tk, "-Map") == 0 || strcmp(tk, "-map") == 0) allowed &= !refuse_output(next, "the map", r, lines);
    else if (strncmp(tk, "-Map=", 5) == 0) allowed &= !refuse_output(tk + 5, "the map", r, lines);
    else if (!linker_option_takes_value(tk)) continue;
    if (next) t++;
  }
  free(linker);
  av_free(&seq);
  if (deps->file[0]) allowed &= !refuse_output(deps->file, "the dependency file", r, lines);
  if (!named && compiles) allowed &= !refuse_output(".", "into the directory", r, lines);
  return allowed;
}

/* Add lines to the record of the replayed build (several compiles write it at the same time) */
static void append_replay_record(const char *file, const tmt_strbuf *lines) {
  if (!file || !file[0] || !lines->len) return;
  int fd = open(file, O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC | O_NOFOLLOW, 0600);
  bool ok = fd >= 0 && lock_fd(fd, true) && write(fd, lines->data, lines->len) == (ssize_t)lines->len;
  if (!ok) fprintf(stderr, "tmt-cc: cannot record the compile in %s: %s\n", file, strerror(errno));
  if (fd >= 0) close(fd); /* and unlocks */
}

/* The mutated source as this command finds it: the build may have written it since tmtc checked it. Whatever
   the command compiles may include it. False, with the line that tells tmtc, when it sends signals or cannot be
   checked. TMT_REPLAY_SIGNAL_TARGET is empty when it may (--allow-signal-code), or nothing is mutated */
static bool replay_target_may_run(tmt_strbuf *lines) {
  const char *target = getenv("TMT_REPLAY_SIGNAL_TARGET");
  struct stat st;
  /* Not there: this command cannot read it either. tmtc looks once more after the build */
  if (!target || !target[0] || (lstat(target, &st) != 0 && errno == ENOENT)) return true;
  size_t len = 0;
  char *src = tmt_read_file(target, &len);
  const char *call = tmt_text_signal_call(src, len);
  free(src);
  if (!call) return true;
  fprintf(stderr, "tmt-cc: refused: the mutated source %s%s%s, and did not when the run began (--allow-signal-code)\n",
          call[0] ? "calls " : "cannot be checked for calls that send signals", call, call[0] ? "()" : "");
  sb_appendf(lines, "SIGNAL\t%s\n", call);
  return false;
}

/* A command of a build replayed in a copy of the project. The sources it compiles are added to file,
   "<real path>\t<argument>" each, the proof that the mutated copy took part in the build. False when
   the command is to be refused: it compiles the mutated source of the original project, not of the copy,
   so it would test unmutated code, writes outside the copy, or compiles a source that now sends signals */
static bool record_replay_compile(int argc, char **argv, const char *file) {
  static replay_roots r;
  replay_root("TMT_REPLAY_ORIG_ROOT", r.orig);
  replay_root("TMT_REPLAY_OUT_ROOT", r.out);
  replay_root("TMT_REPLAY_COPY_ROOT", r.copy);
  if (!r.out[0]) strcpy(r.out, r.copy);
  replay_root("TMPDIR", r.tmp);
  replay_root("TMT_REPLAY_TARGET", r.target);
  arg_vec args = {0}, srcs = {0};
  dep_args deps;
  read_command_args(argc, argv, &args);
  split_dep_args(&args, &deps);
  collect_compile_sources(&deps.rest, &srcs);
  bool compiles = command_compiles(&deps);
  tmt_strbuf lines;
  sb_init(&lines);
  bool allowed = !r.orig[0] || replay_outputs_allowed(&args, &deps, compiles && srcs.count > 0, &r, &lines);
  allowed &= replay_target_may_run(&lines);
  for (int i = 0; i < srcs.count; i++) {
    char abs_src[PATH_MAX], clean[PATH_MAX];
    if (!realpath(srcs.items[i], abs_src)) continue; /* the compiler says so */
    bool foreign = r.target[0] && strcmp(abs_src, r.target) == 0;
    if (foreign) {
      tmt_sanitize_terminal(srcs.items[i], clean, sizeof(clean));
      fprintf(stderr, "tmt-cc: refused: this build runs in a copy of the project, but it compiles %s of the original. "
                      "Name sources relative to the build directory, not by absolute path\n", clean);
      allowed = false;
    }
    /* One line each whatever the names: a source whose own name breaks lines goes unrecorded, and
       so counts as not compiled */
    if ((!compiles && !foreign) || strpbrk(abs_src, "\t\r\n")) continue;
    sb_appendf(&lines, "%s\t", abs_src);
    for (const char *p = srcs.items[i]; *p; p++) {
      sb_append(&lines, *p == '\t' || *p == '\r' || *p == '\n' ? "?" : p, 1);
    }
    sb_append(&lines, "\n", 1);
  }
  append_replay_record(file, &lines);
  sb_free(&lines);
  dep_args_free(&deps);
  av_free(&srcs);
  av_free(&args);
  return allowed;
}

/* The standard output of a command, NULL when it fails. Its messages are dropped */
static char *capture_stdout(char *const *argv) {
  int fds[2];
  if (pipe(fds) != 0) return NULL;
  pid_t pid = fork();
  if (pid == 0) {
    int null_fd = open("/dev/null", O_WRONLY);
    if (null_fd < 0 || dup2(fds[1], STDOUT_FILENO) < 0 || dup2(null_fd, STDERR_FILENO) < 0) _exit(127);
    close(fds[0]);
    close(fds[1]);
    execvp(argv[0], argv);
    _exit(127);
  }
  close(fds[1]);
  tmt_strbuf text;
  sb_init(&text);
  char buf[8192];
  ssize_t n = 0;
  bool whole = pid > 0;
  while (whole && ((n = read(fds[0], buf, sizeof(buf))) > 0 || (n < 0 && errno == EINTR))) {
    if (n > 0) whole = sb_append(&text, buf, (size_t)n) == 0;
  }
  close(fds[0]);
  int status = 0;
  pid_t waited = -1;
  while (pid > 0 && (waited = waitpid(pid, &status, 0)) < 0 && errno == EINTR) {}
  if (!whole || n < 0 || waited != pid || !WIFEXITED(status) || WEXITSTATUS(status) != 0 || !text.data) {
    sb_free(&text);
    return NULL;
  }
  return text.data;
}

/* The files of a Make dependency list, resolved, as "DEP\t<path>" lines: those of the project or of
   its copy */
static void dependency_lines(const char *text, const replay_roots *r, tmt_strbuf *lines) {
  char name[PATH_MAX], resolved[PATH_MAX];
  size_t n = 0;
  for (const char *p = text;; p++) {
    bool ends = !*p || isspace((unsigned char)*p) || (*p == '\\' && (p[1] == '\n' || p[1] == '\r'));
    if (!ends) {
      if ((*p == '\\' && (p[1] == ' ' || p[1] == '#')) || (*p == '$' && p[1] == '$')) p++;
      if (n + 1 < sizeof(name)) name[n++] = *p;
      continue;
    }
    name[n] = '\0';
    if (n > 0 && name[n - 1] != ':' && realpath(name, resolved) && !strpbrk(resolved, "\t\r\n") &&
        (path_under(resolved, r->orig) || path_under(resolved, r->out))) {
      sb_appendf(lines, "DEP\t%s\n", resolved);
    }
    n = 0;
    if (!*p) break;
  }
}

/* In the check of the copy (TMT_REPLAY_LIST_DEPS): every file the compile read, by the compiler's own
   -M, so that tmtc knows which sources the build takes from the copy, and which from the original (an
   absolute -I, a link) */
static void record_replay_deps(const char *real_cc, int argc, char **argv, const char *file) {
  static replay_roots r;
  replay_root("TMT_REPLAY_ORIG_ROOT", r.orig);
  replay_root("TMT_REPLAY_OUT_ROOT", r.out);
  if (!file || !file[0] || !r.orig[0] || !r.out[0]) return;
  arg_vec args = {0}, srcs = {0}, cmd = {0};
  dep_args deps;
  read_command_args(argc, argv, &args);
  split_dep_args(&args, &deps);
  collect_compile_sources(&deps.rest, &srcs);
  av_push(&cmd, real_cc);
  av_push(&cmd, "-M");
  av_push(&cmd, "-w");
  int at = 0;
  for (int i = 0; i < deps.rest.count; i++) {
    const char *a = deps.rest.items[i];
    if (a[0] != '-') {
      if (at < srcs.count && strcmp(a, srcs.items[at]) == 0) at++, av_push(&cmd, a);
      continue;
    }
    int nval = 0;
    bool keep = tmt_cc_flag_class(a, &nval) == TMT_CCF_PARSE;
    if (keep) av_push(&cmd, a);
    for (; nval > 0 && i + 1 < deps.rest.count; nval--) {
      i++;
      if (keep) av_push(&cmd, deps.rest.items[i]);
    }
  }
  if (at > 0 && command_compiles(&deps)) {
    char *text = capture_stdout(cmd.items);
    tmt_strbuf lines;
    sb_init(&lines);
    if (text) dependency_lines(text, &r, &lines);
    append_replay_record(file, &lines);
    sb_free(&lines);
    free(text);
  }
  dep_args_free(&deps);
  av_free(&cmd);
  av_free(&srcs);
  av_free(&args);
}

int tmt_cc_main(int argc, char **argv, bool is_cxx, bool record_only) {
  const char *real_cc = getenv(is_cxx ? "TMT_REAL_CXX" : "TMT_REAL_CC");
  if (!real_cc || !real_cc[0]) {
#ifdef __APPLE__
    real_cc = is_cxx ? "/usr/bin/clang++" : "/usr/bin/clang";
#else
    real_cc = is_cxx ? "c++" : "cc";
#endif
  }

  /* Before anything of a session: a replayed build may run this wrapper from a configured build
     tree (CMakeCache.txt) with no session around it */
  const char *replay_record = getenv("TMT_REPLAY_RECORD_FILE");
  const char *replay_orig = getenv("TMT_REPLAY_ORIG_ROOT");
  if ((replay_record && replay_record[0]) || (replay_orig && replay_orig[0])) {
    if (!record_replay_compile(argc, argv, replay_record)) return 1;
    argv[0] = (char *)real_cc;
    int rc = run_argv_sync(argv);
    if (rc == 0 && getenv("TMT_REPLAY_LIST_DEPS")) record_replay_deps(real_cc, argc, argv, replay_record);
    return rc;
  }

  const char *workdir = getenv("TMT_WORK_DIR");
  const char *proj_root = getenv("TMT_PROJECT_ROOT");
  const char *rt_dir = getenv("TMT_RUNTIME_DIR");
  if (!workdir || !workdir[0] || !proj_root || !proj_root[0] || !rt_dir || !rt_dir[0]) {
    /* Outside a TMT session: transparent pass-through */
    arg_vec pass = {0};
    av_push(&pass, real_cc);
    for (int i = 1; i < argc; i++) av_push(&pass, argv[i]);
    int rc = run_argv_sync(pass.items);
    av_free(&pass);
    return rc;
  }

  /* Compare the root and source files in the same physical path namespace. */
  char resolved_root[PATH_MAX];
  if (realpath(proj_root, resolved_root)) proj_root = resolved_root;

  arg_vec args = {0};
  read_command_args(argc, argv, &args);
  static dep_args deps; /* one command per process */
  split_dep_args(&args, &deps);

  /* 1. Classify command action */
  bool passthrough = deps.lists;
  bool compile_only = false;
  bool has_dep_gen = deps.generates;
  for (int i = 0; i < args.count; i++) g_emit_llvm |= strcmp(args.items[i], "-emit-llvm") == 0;
  bool signed_wraps = false;
  for (int i = 0; i < args.count; i++) {
    /* -fno-strict-overflow is -fwrapv under another name. GCC and Clang read a mix with -fstrict-overflow
       differently: taken to wrap */
    if (strcmp(args.items[i], "-fwrapv") == 0 || strcmp(args.items[i], "-fno-strict-overflow") == 0) signed_wraps = true;
    else if (strcmp(args.items[i], "-fno-wrapv") == 0) signed_wraps = false;
  }
  const char *explicit_mf = deps.file[0] ? deps.file : NULL;
  const char *out_path = NULL;
  arg_vec c_inputs = {0};
  arg_vec o_inputs = {0};
  arg_vec abi_flags = {0};
  arg_vec clang_parse_flags = {0};   /* to libclang and the instrumented compile */
  arg_vec narrow_parse_flags = {0};  /* the pre-0.4 subset, retried when libclang rejects the full set */
  arg_vec compile_flags = {0};       /* to the instrumented compile only */

  const arg_vec *flags = &deps.rest; /* the dependency options are in deps */
  for (int i = 0; i < flags->count; i++) {
    const char *a = flags->items[i];
    if (strcmp(a, "-E") == 0 || strcmp(a, "-fsyntax-only") == 0 || strcmp(a, "--version") == 0 ||
        strcmp(a, "-dumpversion") == 0 || strncmp(a, "-print-", 7) == 0 ||
        strcmp(a, "-S") == 0 || strcmp(a, "-###") == 0) {
      passthrough = true;
    } else if (strcmp(a, "-c") == 0) {
      compile_only = true;
    } else if ((strcmp(a, "-o") == 0 || strcmp(a, "--output") == 0) && i + 1 < flags->count) {
      out_path = flags->items[++i];
    } else if (strncmp(a, "--output=", 9) == 0) {
      out_path = a + 9; /* the driver's long form, which GCC and Clang read as -o */
    } else if (a[0] == '-' && a[1] == 'o' && a[2] != '\0' && strcmp(a, "-object") != 0 &&
               strncmp(a, "-objcmt-", 8) != 0 && strncmp(a, "-object-file-name", 17) != 0) {
      out_path = a + 2; /* the joined form, -oapp (-obj.o too: clang reads it as -o bj.o) */
    } else if (strcmp(a, "-target") == 0 || strcmp(a, "-arch") == 0) {
      av_push(&abi_flags, a);
      av_push(&clang_parse_flags, a);
      av_push(&narrow_parse_flags, a);
      if (i + 1 < flags->count) {
        const char *nv = flags->items[++i];
        av_push(&abi_flags, nv);
        av_push(&clang_parse_flags, nv);
        av_push(&narrow_parse_flags, nv);
      }
    } else if (strncmp(a, "--target=", 9) == 0 || strcmp(a, "-m32") == 0 ||
               strcmp(a, "-m64") == 0 || strcmp(a, "-fPIC") == 0 || strcmp(a, "-fpic") == 0) {
      av_push(&abi_flags, a);
      av_push(&clang_parse_flags, a);
      av_push(&narrow_parse_flags, a);
    } else if (a[0] == '-') {
      /* Everything that can change how the source parses goes to libclang (see cc_flags.c);
         a flag's separate value is never taken for an input file */
      int nval = 0;
      int cls = tmt_cc_flag_class(a, &nval);
      arg_vec *dest = cls == TMT_CCF_PARSE ? &clang_parse_flags : cls == TMT_CCF_COMPILE ? &compile_flags : NULL;
      bool narrow = tmt_cc_flag_conservative(a); /* a subset of TMT_CCF_PARSE (test_cc_flags) */
      if (dest) av_push(dest, a);
      if (narrow) av_push(&narrow_parse_flags, a);
      for (; nval > 0 && i + 1 < flags->count; nval--) { /* -sectcreate takes three */
        i++;
        if (dest) av_push(dest, flags->items[i]);
        if (narrow) av_push(&narrow_parse_flags, flags->items[i]);
      }
    } else {
      if (has_ext(a, ".c")) av_push(&c_inputs, a);
      else if (tmt_file_is_object(a)) av_push(&o_inputs, a); /* by content: foo.os, foo.lo, foo */
    }
  }

  /* A link may name its output to the linker alone: the manifest and the output record go by that
     name, not a.out. The linker's arguments are those of every -Wl, (split at commas) and
     -Xlinker, in order; "-o X", "--output=X" and "--output X" name it, and "-oX" off Apple (ld64
     has options that start so, -order_file). The driver passes its own -o first, so one given to
     the linker wins (-o tmp -Wl,-o,app writes app) */
  const char *driver_out = out_path; /* what the driver names (dependency files go by it) */
  if (!passthrough && !compile_only) {
    static char linker_out[PATH_MAX]; /* one link per process */
    arg_vec seq = {0};
    bool *linker = (bool *)calloc(TMT_LINK_ARGS_CAP + 1, sizeof(bool));
    if (linker) flatten_link_args(&args, &seq, linker); /* response files read too */
    for (int t = 0; linker && t < seq.count; t++) {
      if (!linker[t]) continue;
      const char *tk = seq.items[t];
      const char *v = NULL;
      if (linker_option_takes_value(tk)) { /* -Map,-output.map names no output */
        if (t + 1 < seq.count && linker[t + 1]) t++;
        continue;
      }
      if ((strcmp(tk, "-o") == 0 || strcmp(tk, "--output") == 0) && t + 1 < seq.count && linker[t + 1]) {
        v = seq.items[++t];
      } else if (strncmp(tk, "--output=", 9) == 0 && tk[9]) {
        v = tk + 9;
      }
#ifndef __APPLE__
      else if (tk[0] == '-' && tk[1] == 'o' && tk[2] && tk[2] != '-') {
        v = tk + 2;
      }
#endif
      if (v && v[0] && strlen(v) < sizeof(linker_out)) {
        snprintf(linker_out, sizeof(linker_out), "%s", v); /* the last one counts, as for the linker */
        out_path = linker_out;
      }
    }
    free(linker);
    av_free(&seq);
  }

  if (record_only || (is_cxx && getenv("TMT_RECORD_CXX"))) {
    /* Keep the original command, including response files, for the actual build. */
    argv[0] = (char *)real_cc;
    compile_outputs outputs = { .compile_only = compile_only, .out_path = out_path };
    if (!passthrough && getenv("TMT_COMPILE_RECORDS")) note_compile_outputs(&args, &outputs);
    int rc = run_argv_sync(argv);
    if (!passthrough && rc == 0) record_header_contexts(workdir, current_build_id(workdir), &args, &clang_parse_flags, &outputs);
    free(outputs.before);
    av_free(&args); av_free(&c_inputs); av_free(&o_inputs);
    av_free(&abi_flags); av_free(&clang_parse_flags); av_free(&narrow_parse_flags); av_free(&compile_flags);
    return rc;
  }

  /* A link of archives alone (cc -o tests libmain.a libfoo.a) needs the runtime when one of them holds
     instrumented objects */
  bool archive_link = false;
  /* Objects named to the linker alone (-Wl,@libs.rsp): linked like those of the command */
  if (!passthrough && !compile_only) collect_linker_objects(&args, &o_inputs);
  if (!passthrough && !compile_only && c_inputs.count == 0 && o_inputs.count == 0) {
    arg_vec al = {0};
    collect_link_archives(&args, &al);
    for (int i = 0; i < al.count && !archive_link; i++) {
      seen_file f;
      archive_link = archive_instrumented(workdir, al.items[i], NULL, &f);
      unsee(&f);
    }
    av_free(&al);
  }
  const char *header_env = getenv("TMT_HEADER_CONTEXTS");
  bool capture_headers = !passthrough && header_env && strcmp(header_env, "1") == 0;
  uint64_t build_id = current_build_id(workdir);
  /* Also the compiles no target needs: a header outside the project that only a test reads decides
     verdicts as well, and the next build may keep the test's object */
  compile_outputs outputs = { .compile_only = compile_only, .out_path = out_path };
  if (compile_only && !passthrough && getenv("TMT_COMPILE_RECORDS")) note_compile_outputs(&args, &outputs);
  if (passthrough || (c_inputs.count == 0 && o_inputs.count == 0 && !archive_link)) {
    arg_vec pass = {0};
    av_push(&pass, real_cc);
    for (int i = 0; i < args.count; i++) av_push(&pass, args.items[i]);
    int rc = 0;
    if (compile_only) record_plain_compile(workdir, &args, out_path, pass.items, &rc); /* assembly, C++ */
    else rc = run_argv_sync(pass.items);
    if (capture_headers && rc == 0) record_header_contexts(workdir, build_id, &args, &clang_parse_flags, &outputs);
    free(outputs.before);
    av_free(&pass); av_free(&args); av_free(&c_inputs); av_free(&o_inputs);
    av_free(&abi_flags); av_free(&clang_parse_flags); av_free(&narrow_parse_flags); av_free(&compile_flags);
    return rc;
  }

  cc_targets targets;
  if (load_targets(&targets) != 0) {
    /* Scoping cannot be honoured: compile unmutated rather than mutate the wrong code */
    fprintf(stderr, "tmt-cc: cannot read the target list (TMT_TARGETS_FILE)\n");
    arg_vec pass = {0};
    av_push(&pass, real_cc);
    for (int i = 0; i < args.count; i++) av_push(&pass, args.items[i]);
    int prc = run_argv_sync(pass.items);
    free(outputs.before);
    av_free(&pass); av_free(&args); av_free(&c_inputs); av_free(&o_inputs);
    av_free(&abi_flags); av_free(&clang_parse_flags); av_free(&narrow_parse_flags); av_free(&compile_flags);
    return prc != 0 ? prc : 1;
  }
  const char *inc_env = targets.inc;
  const char *exc_env = targets.exc;
  const char *prof_env = getenv("TMT_PROFILE");
  int profile = prof_env ? atoi(prof_env) : TMT_PROFILE_TARGETED;
  /* 2. Compile each in-scope .c individually with highest-priority -iquote <orig_dir> */
  char inst_dir[1024];
  snprintf(inst_dir, sizeof(inst_dir), "%s/inst", workdir);
  tmt_mkdir_p(inst_dir);

  arg_vec final_cmd = {0};
  av_push(&final_cmd, real_cc);

  arg_vec linked_objs = {0};
  for (int i = 0; i < o_inputs.count; i++) av_push(&linked_objs, o_inputs.items[i]);

  /* Sources of every kind the command compiles (C, assembly, C++, after -x) */
  int n_compile_sources = 0;
  {
    arg_vec srcs = {0};
    collect_compile_sources(&args, &srcs);
    n_compile_sources = srcs.count;
    av_free(&srcs);
  }

  /* If compile_only with a single source, an in-scope .c, compile directly to target -o */
  if (compile_only && c_inputs.count == 1 && n_compile_sources == 1) {
    char abs_src[PATH_MAX], input[PATH_MAX], orig_dir[PATH_MAX];
    char rel_src[512];
    if (realpath(c_inputs.items[0], abs_src) && named_source(c_inputs.items[0], input, orig_dir) &&
        path_in_scope(abs_src, proj_root, inc_env, exc_env, rel_src)) {
      tmt_scan_opts sopts = { .project_root = proj_root, .profile = profile, .include_headers = false, .signed_wraps = signed_wraps,
                              .line_ranges = targets.lrs, .line_range_count = targets.nlr };
      tmt_site_list sites;
      int scan_rc = scan_source(workdir, build_id, abs_src, rel_src, input, &clang_parse_flags,
                                &narrow_parse_flags, &sopts, &sites);

      if (scan_rc == 0) drop_unwanted_probes(&sites, &targets.rules);
      if (scan_rc == 0 && sites.count > 0) {
      without_switches:;
        size_t slen = 0;
        char *src = tmt_read_file(abs_src, &slen);
        uint32_t base_id = assign_site_ids(workdir, &sites);
        tmt_instrument_set_source_name(c_inputs.items[0]);
        char *inst_src = NULL;
        size_t inst_len = 0;
        char *by_path = NULL;
        const bool checked = base_id != UINT32_MAX && src && record_signal_source(workdir, build_id, &sites, rel_src, src, slen);
        if (src && !checked) note_failure(rel_src, base_id == UINT32_MAX ? "site-reservation-failed" : "signal-check-not-recorded");
        if (checked && tmt_instrument_source(src, slen, &sites, base_id, build_id, &inst_src, &inst_len) == 0 &&
            (by_path = include_runtime_by_path(inst_src, &inst_len, rt_dir)) != NULL) {
          free(inst_src);
          inst_src = by_path;
          char *own = include_own_dir_by_path(inst_src, &inst_len, orig_dir);
          if (own) {
            free(inst_src);
            inst_src = own;
          }
          char tmp_c[1280];
          instrumented_source_path(inst_dir, base_id, c_inputs.items[0], keeps_temps(&args), tmp_c);
          tmt_write_file_atomic(tmp_c, inst_src, inst_len);

          arg_vec cc_cmd = {0};
          av_push(&cc_cmd, real_cc);
          av_push(&cc_cmd, "-w"); /* the probes' warnings are not the project's: -Werror must not stop on them */
          if (!own) {
            av_push(&cc_cmd, "-iquote");
            av_push(&cc_cmd, orig_dir);
          }
          /* -MF - writes to standard output: through a file here, put right, then copied */
          bool dep_to_stdout = explicit_mf && strcmp(explicit_mf, "-") == 0;
          char stdout_dep[1024];
          if (dep_to_stdout) stdout_dep_path(workdir, stdout_dep, sizeof(stdout_dep));
          for (int i = 0; i < args.count; i++) {
            if (strcmp(args.items[i], c_inputs.items[0]) == 0) av_push(&cc_cmd, tmp_c);
            else if (dep_to_stdout) push_dep_to_file(&cc_cmd, &args, &i, stdout_dep);
            else av_push(&cc_cmd, args.items[i]);
          }
          char obj_path[1024];
          if (out_path) {
            snprintf(obj_path, sizeof(obj_path), "%s", out_path);
          } else {
            plain_object_path(NULL, c_inputs.items[0], obj_path, sizeof(obj_path)); /* foo.o, foo.bc */
            av_push(&cc_cmd, "-o");
            av_push(&cc_cmd, obj_path);
          }
          out_state obj_before = { .exists = false };
          obj_before.exists = stat(obj_path, &obj_before.st) == 0;
          char dep_path[1024] = "";
          out_state def_dep_before = { .exists = false };
          out_state mf_dep_before = { .exists = false };
          if (has_dep_gen && !dep_to_stdout) {
            default_dep_path(obj_path, dep_path, sizeof(dep_path));
            def_dep_before.exists = stat(dep_path, &def_dep_before.st) == 0;
            if (explicit_mf) mf_dep_before.exists = stat(explicit_mf, &mf_dep_before.st) == 0;
          }
          char first_err[512];
          int rc = run_argv_first_error(cc_cmd.items, first_err, sizeof(first_err));
          av_free(&cc_cmd);

          /* Only an object this compile wrote (-### writes none): an untouched one is no
             instrumented object, and gets no sidecar either */
          if (rc == 0) {
            seen_file made;
            if (see_file(obj_path, &made) && state_changed(&obj_before, &made.st)) {
              write_obj_sidecar(workdir, obj_path, &made, profile, build_id, base_id, &sites);
              (void)record_seen(&made, 'O');
            }
            unsee(&made);
            if (has_dep_gen) {
              if (dep_to_stdout) {
                fix_depfile(stdout_dep, tmp_c, c_inputs.items[0], NULL, NULL, rt_dir, &args);
                print_dep_file(stdout_dep);
              } else {
                /* Fix only the dependency file(s) actually created or modified by this compile. */
                struct stat after_st;
                bool mf_updated = explicit_mf && stat(explicit_mf, &after_st) == 0 &&
                                  state_changed(&mf_dep_before, &after_st);
                if (mf_updated) {
                  fix_depfile(explicit_mf, tmp_c, c_inputs.items[0], NULL, NULL, rt_dir, &args);
                } else if (dep_path[0] && stat(dep_path, &after_st) == 0 &&
                           state_changed(&def_dep_before, &after_st)) {
                  fix_depfile(dep_path, tmp_c, c_inputs.items[0], NULL, NULL, rt_dir, &args);
                } else if (explicit_mf) {
                  fix_depfile(explicit_mf, tmp_c, c_inputs.items[0], NULL, NULL, rt_dir, &args);
                } else if (dep_path[0]) {
                  fix_depfile(dep_path, tmp_c, c_inputs.items[0], NULL, NULL, rt_dir, &args);
                }
              }
            }
            if (capture_headers) record_header_contexts(workdir, build_id, &args, &clang_parse_flags, &outputs);
            free(outputs.before);
            free(inst_src); free(src); tmt_site_list_free(&sites);
            targets_free(&targets); av_free(&final_cmd); av_free(&linked_objs); av_free(&args);
            av_free(&c_inputs); av_free(&o_inputs); av_free(&abi_flags); av_free(&clang_parse_flags); av_free(&narrow_parse_flags); av_free(&compile_flags);
            return 0;
          }
          if (dep_to_stdout) unlink(stdout_dep);
          free(inst_src);
          if (unswitch_refused(&sites)) { /* once more with fewer probes, before the source is given up */
            free(src);
            goto without_switches;
          }
          note_compile_failure(rel_src, first_err);
        } else if (src && inst_src) {
          free(inst_src);
          note_failure(rel_src, "runtime-include-failed");
        }
        free(src);
      } else if (scan_rc != 0) {
        note_failure(rel_src, "libclang-parse-failed");
      }
      tmt_site_list_free(&sites);
    }
    /* Out-of-scope or fallback pass-through for -c */
    for (int i = 0; i < args.count; i++) av_push(&final_cmd, args.items[i]);
    int rc = 0;
    record_plain_compile(workdir, &args, out_path, final_cmd.items, &rc);
    record_failures(workdir, rc == 0);
    if (capture_headers && rc == 0) record_header_contexts(workdir, build_id, &args, &clang_parse_flags, &outputs);
    free(outputs.before);
    targets_free(&targets); av_free(&final_cmd); av_free(&linked_objs); av_free(&args);
    av_free(&c_inputs); av_free(&o_inputs); av_free(&abi_flags); av_free(&clang_parse_flags); av_free(&narrow_parse_flags); av_free(&compile_flags);
    return rc;
  }

  /* 3. Link command (possibly with direct .c inputs): split-compile in-scope .c, then link + runtime */
  int n_compiled_here = 0;
  bool prefix_deps = has_dep_gen && !compile_only && !explicit_mf && !driver_out && implicit_dep_prefix(real_cc);
  /* A link whose compiles all write one dependency file (-MF, or the output's name) leaves in it
     those of the source it compiles last; when that is a split one and the link still compiles
     others after it, its contents are put back after the link */
  char *last_dep_text = NULL;
  size_t last_dep_len = 0;
  char last_dep_path[1024] = {0};
  char last_source_buf[PATH_MAX] = {0}; /* the vector's strings are its own copies */
  const char *last_source = NULL;
  {
    arg_vec all_srcs = {0};
    collect_compile_sources(&args, &all_srcs);
    if (all_srcs.count) {
      snprintf(last_source_buf, sizeof(last_source_buf), "%s", all_srcs.items[all_srcs.count - 1]);
      last_source = last_source_buf;
    }
    av_free(&all_srcs);
  }

  for (int i = 0; i < args.count; i++) {
    const char *a = args.items[i];
    if (has_ext(a, ".c")) {
      char abs_src[PATH_MAX], input[PATH_MAX], orig_dir[PATH_MAX];
      char rel_src[512];
      if (realpath(a, abs_src) && named_source(a, input, orig_dir) &&
          path_in_scope(abs_src, proj_root, inc_env, exc_env, rel_src)) {
        tmt_scan_opts sopts = { .project_root = proj_root, .profile = profile, .include_headers = false, .signed_wraps = signed_wraps,
                                .line_ranges = targets.lrs, .line_range_count = targets.nlr };
        tmt_site_list sites;
        arg_vec in_parse = {0}, in_narrow = {0};
        flags_for_input(&clang_parse_flags, &args, i, &in_parse);
        flags_for_input(&narrow_parse_flags, &args, i, &in_narrow);
        int scan_rc = scan_source(workdir, build_id, abs_src, rel_src, input, &in_parse,
                                  &in_narrow, &sopts, &sites);
        av_free(&in_narrow);

        if (scan_rc == 0) drop_unwanted_probes(&sites, &targets.rules);
        if (scan_rc == 0 && sites.count > 0) {
        link_without_switches:;
          size_t slen = 0;
          char *src = tmt_read_file(abs_src, &slen);
          uint32_t base_id = assign_site_ids(workdir, &sites);
          tmt_instrument_set_source_name(a);
          char *inst_src = NULL;
          size_t inst_len = 0;
          char *by_path = NULL;
          const bool checked = base_id != UINT32_MAX && src && record_signal_source(workdir, build_id, &sites, rel_src, src, slen);
          if (src && !checked) note_failure(rel_src, base_id == UINT32_MAX ? "site-reservation-failed" : "signal-check-not-recorded");
          if (checked && tmt_instrument_source(src, slen, &sites, base_id, build_id, &inst_src, &inst_len) == 0 &&
              (by_path = include_runtime_by_path(inst_src, &inst_len, rt_dir)) != NULL) {
            free(inst_src);
            inst_src = by_path;
            char *own = include_own_dir_by_path(inst_src, &inst_len, orig_dir);
            if (own) {
              free(inst_src);
              inst_src = own;
            }
            char tmp_c[1280], tmp_o[1280];
            instrumented_source_path(inst_dir, base_id, a, keeps_temps(&args), tmp_c);
            snprintf(tmp_o, sizeof(tmp_o), "%s/tu_%ld_%u.o", inst_dir, (long)getpid(), base_id);
            tmt_write_file_atomic(tmp_c, inst_src, inst_len);

            arg_vec cc_cmd = {0};
            av_push(&cc_cmd, real_cc);
            av_push(&cc_cmd, "-w");
            if (!own) {
              av_push(&cc_cmd, "-iquote");
              av_push(&cc_cmd, orig_dir);
            }
            /* The command's own flags minus output, dependency, linker and warning flags */
            for (int j = 0; j < in_parse.count; j++) av_push(&cc_cmd, in_parse.items[j]);
            for (int j = 0; j < compile_flags.count; j++) av_push(&cc_cmd, compile_flags.items[j]);
            for (int j = 0; j < abi_flags.count; j++) av_push(&cc_cmd, abi_flags.items[j]);
            char dep_path[1024] = {0};
            bool dep_to_stdout = false;
            char obj_name[1024]; /* where this compile puts the object: foo.o, foo.bc */
            plain_object_path(NULL, a, obj_name, sizeof(obj_name));
            const char *dep_target = !compile_only && driver_out ? driver_out : obj_name;
            if (has_dep_gen) {
              /* -MF - writes to standard output: through a file here, put right, then copied */
              dep_to_stdout = explicit_mf && strcmp(explicit_mf, "-") == 0;
              if (dep_to_stdout) stdout_dep_path(workdir, dep_path, sizeof(dep_path));
              else if (explicit_mf) snprintf(dep_path, sizeof(dep_path), "%s", explicit_mf);
              else if (compile_only) default_dep_path(obj_name, dep_path, sizeof(dep_path));
              else if (driver_out) default_dep_path(driver_out, dep_path, sizeof(dep_path)); /* build/libfoo.so -> build/libfoo.d */
              else {
                const char *base = strrchr(a, '/');
                base = base ? base + 1 : a;
                snprintf(dep_path, sizeof(dep_path), "%s%.*s.d", prefix_deps ? "a-" : "",
                         (int)strlen(base) - 2, base); /* a is a .c input */
              }
              if (deps.pp_mode && !strchr(dep_path, ',')) {
                /* As it was given: the target is the compiler's choice then, and fix_depfile's to
                   put right */
                tmt_strbuf wp;
                sb_init(&wp);
                sb_appendf(&wp, "-Wp,%s,%s", deps.pp_mode, dep_path);
                av_push(&cc_cmd, wp.data);
                sb_free(&wp);
              } else {
                /* -MD / -MMD as the command gives them, in order: GCC takes -MMD if any, clang the last */
                for (int j = 0; j < deps.modes.count; j++) av_push(&cc_cmd, deps.modes.items[j]);
                av_push(&cc_cmd, "-MF");
                av_push(&cc_cmd, dep_path);
                if (!deps.named) { /* the object, unless the command names targets */
                  av_push(&cc_cmd, "-MT");
                  av_push(&cc_cmd, dep_target);
                }
              }
              if (deps.phony) av_push(&cc_cmd, "-MP"); /* phony targets for the headers, as asked */
              for (int j = 0; j < deps.targets.count; j++) av_push(&cc_cmd, deps.targets.items[j]);
            }
            /* -c of several sources: the object goes where the compiler puts it (foo.c -> foo.o) */
            if (compile_only) plain_object_path(NULL, a, tmp_o, sizeof(tmp_o));
            av_push(&cc_cmd, "-c");
            av_push(&cc_cmd, tmp_c);
            av_push(&cc_cmd, "-o");
            av_push(&cc_cmd, tmp_o);

            char first_err[512];
            int crc = run_argv_first_error(cc_cmd.items, first_err, sizeof(first_err));
            av_free(&cc_cmd);
            free(inst_src); free(src);

            if (crc == 0) {
              seen_file made;
              (void)see_file(tmp_o, &made);
              write_obj_sidecar(workdir, tmp_o, &made, profile, build_id, base_id, &sites);
              if (has_dep_gen && dep_path[0]) fix_depfile(dep_path, tmp_c, a, tmp_o, dep_target, rt_dir, &args);
              if (has_dep_gen && dep_path[0] && !compile_only && !dep_to_stdout && last_source &&
                  strcmp(a, last_source) == 0) {
                free(last_dep_text);
                last_dep_text = tmt_read_file(dep_path, &last_dep_len);
                char resolved_dep[PATH_MAX]; /* a link to the file: the file is rewritten */
                snprintf(last_dep_path, sizeof(last_dep_path), "%s", realpath(dep_path, resolved_dep) ? resolved_dep : dep_path);
              }
              if (dep_to_stdout) print_dep_file(dep_path);
              if (compile_only) {
                n_compiled_here++; /* written already; the rest of the command compiles the others */
                (void)record_seen(&made, 'O'); /* instrumented: removed at the end */
              } else {
                /* an object in place of the source: not read in the -x language still in effect */
                const char *lang = lang_at(&args, i);
                if (lang) av_push(&final_cmd, "-x"), av_push(&final_cmd, "none");
                av_push(&final_cmd, tmp_o);
                if (lang) av_push(&final_cmd, "-x"), av_push(&final_cmd, lang);
                av_push(&linked_objs, tmp_o);
              }
              unsee(&made);
              tmt_site_list_free(&sites);
              av_free(&in_parse);
              continue;
            }
            /* Never fall back to the plain source silently: its sites would vanish from the report */
            if (dep_to_stdout) unlink(dep_path);
            if (unswitch_refused(&sites)) goto link_without_switches;
            note_compile_failure(rel_src, first_err);
          } else {
            if (src && inst_src) note_failure(rel_src, "runtime-include-failed");
            free(inst_src);
            free(src);
          }
        } else if (scan_rc != 0) {
          note_failure(rel_src, "libclang-parse-failed");
        }
        tmt_site_list_free(&sites);
        av_free(&in_parse);
      }
    }
    av_push(&final_cmd, a);
  }

  /* A link left compiling no source of its own (every one split out) writes no dependency file:
     the split compiles did. One that still compiles sources (outside the targets, without
     sites) keeps the flags for them */
  bool final_keeps_dep_flags = false;
  if (!compile_only && has_dep_gen) {
    arg_vec rest = {0}, srcs = {0};
    for (int i = 1; i < final_cmd.count; i++) av_push(&rest, final_cmd.items[i]);
    collect_compile_sources(&rest, &srcs);
    final_keeps_dep_flags = srcs.count > 0;
    if (srcs.count == 0) {
      arg_vec kept = {0};
      dep_args left;
      split_dep_args(&rest, &left);
      av_push(&kept, final_cmd.items[0]);
      for (int i = 0; i < left.rest.count; i++) av_push(&kept, left.rest.items[i]);
      dep_args_free(&left);
      av_free(&final_cmd);
      final_cmd = kept;
    }
    av_free(&rest);
    av_free(&srcs);
  }

  /* Always attach ABI-matched C11 runtime archive on link commands (always build RT with C compiler) */
  const char *rt_cc = getenv("TMT_REAL_CC");
  if (!rt_cc || !rt_cc[0]) {
#ifdef __APPLE__
    rt_cc = "/usr/bin/clang";
#else
    rt_cc = "cc";
#endif
  }
  char rt_archive[1024];
  if (!compile_only && ensure_runtime_archive(rt_cc, workdir, rt_dir, &abi_flags, rt_archive) == 0) {
    /* not read in an -x language still in effect after the last input */
    if (lang_at(&args, args.count)) av_push(&final_cmd, "-x"), av_push(&final_cmd, "none");
    av_push(&final_cmd, rt_archive);
    av_push(&final_cmd, "-lm");
    av_push(&final_cmd, "-lpthread");
  }

  /* What the link writes; recorded only when this link wrote it (a file it did not touch is not
     instrumented) */
  const char *link_out = out_path ? out_path : "a.out";
  out_state link_before = { .exists = false };
  link_before.exists = stat(link_out, &link_before.st) == 0; /* what the driver writes through a link, too */
  seen_file made = { .dirfd = -1, .fd = -1 };
  bool unlogged = false;
  link_target target = { .path = "" };
  arg_vec archives = {0};
  if (!compile_only) collect_link_archives(&args, &archives);
  int rc = 0;
  /* a -c of several sources: the objects of those passed through are the build's own (an
     instrumented one carries the marker, so listing it as well changes nothing) */
  if (compile_only) {
    if (n_compiled_here < n_compile_sources) record_plain_compile(workdir, &args, out_path, final_cmd.items, &rc);
  } else {
    rc = begin_link(link_out, &target) == 0 ? run_argv_sync(final_cmd.items) : 1;
    /* At once, and only here: from now on another step of the build may write the output. All that is
       logged, and looked at, is what the linker left */
    bool seen = see_file(link_out, &made);
    if (seen && strcmp(made.path, target.path) == 0) {
      target.after = (out_state){ .exists = true, .st = made.st };
      target.dir = made.dir;
    } else if (target.path[0]) { /* the linker put a file in the place of a symbolic link */
      seen_file f;
      see_resolved(target.path, &f);
      target.after = (out_state){ .exists = f.exists, .st = f.st };
      target.dir = f.dir;
      unsee(&f);
    }
    (void)link_runs(target.path, false);
    bool failed = rc != 0 && target.path[0] && target.after.exists && state_changed(&target.before, &target.after.st);
    /* Only a program that holds instrumented code (from an object, or an archive member the link
       pulled in): one of plain sources, such as a generator, is left whatever it links. Also after
       a failed command: a launcher may link and then fail a later step (signing) */
    int holds = seen && state_changed(&link_before, &made.st) ? look_for_instrumented_code(&made) : 0;
    if ((holds < 0 || !log_link_end(&target, failed ? 'F' : 'C', holds > 0 ? &made : NULL)) && getenv("TMT_SAVED_OUTPUTS") && rc == 0) {
      fprintf(stderr, "tmt-cc: --restore-outputs: cannot record the end of the link of %s\n", link_out);
      unlogged = true; /* the command fails, once the manifest is written */
    }
    /* the command's last source was split out, yet the link compiled others after it into the
       same dependency file: the last source's dependencies are what the plain build leaves */
    if (last_dep_text && final_keeps_dep_flags) tmt_write_file_atomic(last_dep_path, last_dep_text, last_dep_len);
  }
  free(last_dep_text);
  record_failures(workdir, rc == 0);
  /* (a dry run, -###, never gets here: it is passed through) The output may be named to the
     linker alone (-Wl,-o,app): the manifest is written all the same, and only an output seen
     written is recorded for removal */
  /* a -c links nothing: the manifest of an earlier link (a.out) is kept */
  if (rc == 0 && !compile_only) finalize_link_manifest(workdir, build_id, &linked_objs, &archives, out_path, &made);
  if (unlogged) rc = 1;
  unsee(&made);
  /* Also after a failed link: the archive was made all the same, and its target depends on the
     sources alone, so the next plain build would take it */
  if (!compile_only) record_instrumented_archives(workdir, &archives);
  av_free(&archives);

  if (capture_headers && rc == 0) record_header_contexts(workdir, build_id, &args, &clang_parse_flags, &outputs);
  free(outputs.before);
  targets_free(&targets); av_free(&final_cmd); av_free(&linked_objs); av_free(&args);
  av_free(&c_inputs); av_free(&o_inputs); av_free(&abi_flags); av_free(&clang_parse_flags); av_free(&narrow_parse_flags); av_free(&compile_flags);
  return rc;
}
