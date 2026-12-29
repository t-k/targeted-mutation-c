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
#include "tmt_gate_policy.h"

#include <ctype.h>

#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

/* Baseline format (line-oriented TSV, schema 2):
 * BLV2\t<id>\t<file>\t<fn>\t<rule>\t<original>\t<replacement>\t<reason>
 */
#define BASELINE_PREFIX "# targeted-mutation-c baseline"
#define BASELINE_HEADER BASELINE_PREFIX " schema 2"

/* Validate every line before suppressing any mutants or starting a merge. */
static int read_baseline(const char *path, bool writing, bool replace, char **out, char *err, size_t cap) {
  *out = NULL;
  struct stat st;
  int st_rc = writing ? lstat(path, &st) : stat(path, &st);
  if (st_rc != 0) {
    if (writing && errno == ENOENT) return 0;
    snprintf(err, cap, "cannot stat baseline file '%s': %s", path, strerror(errno));
    return -1;
  }
  if (!S_ISREG(st.st_mode)) {
    snprintf(err, cap, "baseline '%s' must be a regular file%s", path, writing ? " (symlinks rejected)" : "");
    return -1;
  }
  int oflags = O_RDONLY | O_NONBLOCK | O_CLOEXEC | (writing ? O_NOFOLLOW : 0);
  int fd = open(path, oflags);
  struct stat opened;
  size_t len = 0;
  char *buf = NULL;
  if (fd >= 0) {
    if (fstat(fd, &opened) == 0 && opened.st_dev == st.st_dev && opened.st_ino == st.st_ino &&
        S_ISREG(opened.st_mode)) {
      buf = read_fd_all(fd, &len);
    }
    close(fd);
  }
  if (!buf || len != (size_t)st.st_size) {
    free(buf);
    snprintf(err, cap, "cannot read baseline file '%s'", path);
    return -1;
  }
  if (memchr(buf, '\0', len)) goto invalid;
  bool recognized = (!writing && len == 0);
  bool saw_header = false;
  for (char *line = buf; *line;) {
    char *nl = strchr(line, '\n');
    char *end = nl ? nl : line + strlen(line);
    if (end > line && end[-1] == '\r') end--;
    size_t n = (size_t)(end - line);
    if (n >= sizeof(BASELINE_PREFIX) - 1 && !memcmp(line, BASELINE_PREFIX, sizeof(BASELINE_PREFIX) - 1)) {
      if (n == sizeof(BASELINE_HEADER) - 1 && !memcmp(line, BASELINE_HEADER, n)) {
        recognized = true;
        saw_header = true;
      } else {
        goto invalid;
      }
    } else if (saw_header && n > 0 && line[0] == '#') {
      /* Allow user comment lines after a valid schema header */
    } else if (n >= 5 && !memcmp(line, "BLV2\t", 5)) {
      const char *id = line + 5;
      const char *tab = memchr(id, '\t', n - 5);
      if (!tab || tab == id || tab - id > 31 || tab + 1 == end) goto invalid;
      for (const char *p = id; p < tab; p++) {
        if (!isxdigit((unsigned char)*p)) goto invalid;
      }
      recognized = true;
    } else if (n >= 5 && !memcmp(line, "BLV1\t", 5)) {
      if (!replace) {
        free(buf);
        snprintf(err, cap, "legacy baseline IDs may have shifted; regenerate with --write-baseline and --replace-baseline");
        return -1;
      }
      if (n == 5) goto invalid;
      recognized = true;
    } else if (n != 0) {
      goto invalid;
    }
    if (!nl) break;
    line = nl + 1;
  }
  if (!recognized) goto invalid;
  *out = buf;
  return 0;

invalid:
  free(buf);
  snprintf(err, cap, "invalid baseline file '%s' (expected schema 2 baseline)", path);
  return -1;
}

int tmt_baseline_validate_write_target(const char *path, bool replace, char *err, size_t err_cap) {
  char *buf;
  int rc = read_baseline(path, true, replace, &buf, err, err_cap);
  free(buf);
  return rc;
}

int tmt_baseline_apply(const char *path, tmt_mutant_list *mutants, char *err, size_t err_cap) {
  char *buf;
  if (read_baseline(path, false, false, &buf, err, err_cap) != 0) return -1;
  char *save;
  for (char *line = strtok_r(buf, "\n", &save); line; line = strtok_r(NULL, "\n", &save)) {
    if (strncmp(line, "BLV2\t", 5) != 0) continue;
    char *id = line + 5;
    *strchr(id, '\t') = '\0';
    for (size_t i = 0; i < mutants->count; i++) {
      if (strcmp(mutants->items[i].id, id) == 0) mutants->items[i].suppressed = 1;
    }
  }
  free(buf);
  return 0;
}

/* A survivor, which the baseline lists */
static bool is_gap(uint32_t v) {
  return v == TMT_V_INPUT_GAP || v == TMT_V_ASSERTION_GAP || v == TMT_V_SOURCE_SURVIVOR ||
         v == TMT_V_PROBED_SURVIVOR || v == TMT_V_UNTESTED_CHANGE || v == TMT_V_WEAKENED_TEST;
}

/* Whether this run judged the mutant: killed, or a survivor. One the tests did not reach, one that
   was ignored or did not compile says nothing of the entry an earlier run wrote */
static bool judged_here(const tmt_mutant_list *mutants, const char *id) {
  for (size_t i = 0; i < mutants->count; i++) {
    const tmt_mutant *m = &mutants->items[i];
    if ((m->verdict == TMT_V_KILLED || is_gap(m->verdict)) && strcmp(m->id, id) == 0) return true;
  }
  return false;
}

int tmt_baseline_write(const char *path, const tmt_mutant_list *mutants,
                       bool replace, const tmt_stats *stats, char *err, size_t err_cap) {
  if (stats->interrupted || stats->incomplete > 0 || (stats->diagnostic_complete && stats->unevaluated > 0)) {
    snprintf(err, err_cap, "refusing to update baseline: run was incomplete or interrupted");
    return -1;
  }
  bool held = false;
  for (size_t i = 0; i < mutants->count; i++) held |= tmt_mutant_held_for_signals(&mutants->items[i]);
  if (!tmt_baseline_may_write(stats->total_mutants, stats->killed, stats->survived, stats->ignored, held,
                              stats->diagnostic_complete)) {
    snprintf(err, err_cap, "%s", stats->ignored > 0 || stats->diagnostic_complete
                                   ? "refusing to update baseline: the run judged no mutant"
                                   : "refusing to overwrite baseline with empty/all-unreached run");
    return -1;
  }

  char *old;
  if (read_baseline(path, true, replace, &old, err, err_cap) != 0) return -1;
  tmt_strbuf sb;
  sb_init(&sb);
  bool ok = sb_append_str(&sb, BASELINE_HEADER "\n") == 0;

  /* When merging (!replace), keep the entries of mutants this run did not judge */
  if (old && !replace) {
    char *save;
    for (char *line = strtok_r(old, "\n", &save); ok && line; line = strtok_r(NULL, "\n", &save)) {
      if (strncmp(line, "BLV2\t", 5) != 0) continue;
      char *id = line + 5;
      char *tab = strchr(id, '\t');
      *tab = '\0';
      const bool judged = judged_here(mutants, id);
      *tab = '\t';
      if (!judged) ok = sb_append_str(&sb, line) == 0 && sb_append(&sb, "\n", 1) == 0;
    }
  }
  free(old);

  for (size_t i = 0; ok && i < mutants->count; i++) {
    const tmt_mutant *m = &mutants->items[i];
    if (is_gap(m->verdict)) {
      char o_clean[256], r_clean[256];
      tmt_sanitize_terminal(m->original, o_clean, sizeof(o_clean));
      tmt_sanitize_terminal(m->replacement, r_clean, sizeof(r_clean));
      ok = sb_appendf(&sb, "BLV2\t%s\t%s\t%s\t%s\t%s\t%s\tbaseline\n",
                      m->id, m->file, m->enclosing_fn, tmt_rule_name(m->rule), o_clean, r_clean) == 0;
    }
  }

  int rc = ok ? tmt_write_file_atomic(path, sb.data, sb.len) : -1;
  sb_free(&sb);
  if (rc != 0) {
    snprintf(err, err_cap, "failed to write baseline '%s'", path);
    return -1;
  }
  return 0;
}

/* A file of at most a header cut short by the first write (no newline yet, and a prefix of "FP2\t"
   or longer): it holds no record, and the next append writes the header again */
static bool fp_char(char c) {
  return isalnum((unsigned char)c) || c == '-' || c == '_';
}

/* Whether a file with no newline is this run's header cut short: a prefix of "FP2\t<fp>" (a
   one-line report such as "FP2\t60" is not one) */
static bool cut_header(const char *head, size_t len, const char *expected_fp) {
  if (memchr(head, '\n', len)) return false;
  size_t n = len < 4 ? len : 4;
  if (memcmp(head, "FP2\t", n) != 0) return false;
  return len <= 4 || (len - 4 <= strlen(expected_fp) && memcmp(head + 4, expected_fp, len - 4) == 0);
}

/* Whether every header in a checkpoint's text is this run's: the first line, and any other "FP"
   line (another run started on the same empty file writes its own further down) */
static bool headers_match(const char *buf, const char *expected_fp) {
  size_t fpl = strlen(expected_fp);
  const char *nl0 = strchr(buf, '\n');
  if (strncmp(buf, "FP2\t", 4) != 0 || !nl0 || (size_t)(nl0 - buf - 4) != fpl || memcmp(buf + 4, expected_fp, fpl) != 0) {
    return false;
  }
  for (const char *h = nl0 + 1; *h;) {
    const char *nl = strchr(h, '\n');
    if (nl && strncmp(h, "FP", 2) == 0 &&
        (strncmp(h, "FP2\t", 4) != 0 || (size_t)(nl - h - 4) != fpl || memcmp(h + 4, expected_fp, fpl) != 0)) {
      return false;
    }
    if (!nl) break;
    h = nl + 1;
  }
  return true;
}

/* Lock a checkpoint for writing, across processes. The lock belongs to the process and goes when
   ANY descriptor of the file is closed: while it is held, the file is read and written through fd
   only. Polled rather than waited for, so a signal tmtc is told to stop on (which may reach
   another thread) ends the wait. */
static bool lock_checkpoint(int fd) {
  struct flock fl;
  memset(&fl, 0, sizeof(fl));
  fl.l_type = F_WRLCK;
  fl.l_whence = SEEK_SET; /* the whole file */
  for (;;) {
    if (tmt_runner_interrupted(NULL)) return false;
    if (fcntl(fd, F_SETLK, &fl) == 0) return true;
    if (errno != EACCES && errno != EAGAIN && errno != EINTR) return false;
    struct timespec ts = {0, 20 * 1000 * 1000};
    nanosleep(&ts, NULL);
  }
}

char *read_fd_all(int fd, size_t *out_len) {
  struct stat st;
  if (fstat(fd, &st) != 0 || st.st_size < 0) return NULL;
  size_t cap = (size_t)st.st_size;
  char *buf = (char *)malloc(cap + 1);
  if (!buf) return NULL;
  size_t len = 0;
  while (len < cap) {
    ssize_t n = pread(fd, buf + len, cap - len, (off_t)len);
    if (n < 0 && errno == EINTR) continue;
    if (n < 0) {
      free(buf);
      return NULL;
    }
    if (n == 0) break;
    len += (size_t)n;
  }
  buf[len] = '\0';
  *out_len = len;
  return buf;
}

/* Whether a whole line has the shape of a record of either version: "RES\t<id>\t<verdict number>\t"
   followed by the rest of its fields */
static bool record_shaped(const char *l, const char *end) {
  if (end - l < 4 || strncmp(l, "RES\t", 4) != 0) return false;
  const char *p = l + 4;
  const char *id_end = memchr(p, '\t', (size_t)(end - p));
  /* a mutant id: up to 16 lowercase hex digits */
  if (!id_end || id_end == p || id_end - p > 16) return false;
  for (const char *h = p; h < id_end; h++) {
    if (!isdigit((unsigned char)*h) && !(*h >= 'a' && *h <= 'f')) return false;
  }
  const char *v = id_end + 1;
  const char *c = v;
  unsigned verdict = 0;
  while (c < end && isdigit((unsigned char)*c) && verdict <= TMT_V_UNEVALUATED) verdict = verdict * 10u + (unsigned)(*c++ - '0');
  if (c == v || c == end || *c != '\t' || verdict < TMT_V_KILLED || verdict > TMT_V_UNEVALUATED) return false;
  /* evidence, witness and timeout evidence follow */
  int tabs = 0;
  for (const char *t = c; t < end; t++) tabs += *t == '\t';
  return tabs >= 3;
}

/* Whether text reads as a checkpoint of some version: a header line "FP2\t<fp>" or "FP\t<fp>" with
   a fingerprint of the form tmtc writes (as long as this run's, of letters, digits, '-' and '_'),
   and every other whole line a header or a record */
static bool looks_like_checkpoint(const char *buf, const char *expected_fp) {
  size_t fpl = strlen(expected_fp);
  if (!buf[0]) return false;
  for (const char *l = buf; *l;) {
    const char *nl = strchr(l, '\n');
    const char *end = nl ? nl : l + strlen(l);
    bool head = strncmp(l, "FP2\t", 4) == 0 || strncmp(l, "FP\t", 3) == 0;
    if (head) {
      const char *f = l + (l[2] == '2' ? 4 : 3);
      /* whole: a header cut short is only ever this run's own (cut_header) */
      if (!nl || (size_t)(end - f) != fpl) return false;
      for (const char *c = f; c < end; c++) {
        if (!fp_char(*c)) return false;
      }
    } else if (l == buf) {
      return false;
    } else if (nl ? !record_shaped(l, end) : strncmp(l, "RES\t", (size_t)(end - l) < 4 ? (size_t)(end - l) : 4) != 0) {
      /* a whole line must be a record; a last line cut short, the start of a record or header */
      return false;
    }
    if (!nl) break;
    l = nl + 1;
  }
  return true;
}

/* A file tmtc may write as a checkpoint: a regular file with no other name (a checkpoint path that
   is a link may lead to a file of the user's) */
static bool own_checkpoint_file(int fd) {
  struct stat st;
  return fstat(fd, &st) == 0 && S_ISREG(st.st_mode) && st.st_nlink == 1;
}

/* Empty a checkpoint whose header is not this run's, in place and under the lock: another run
   that has written a matching checkpoint since is left alone, and an appender holding the file
   sees it empty and writes the header. Only a regular file with no other name is emptied (a
   checkpoint path that is a link may lead to a file of the user's): false otherwise. */
static bool reset_checkpoint(const char *path, const char *expected_fp) {
  int fd = open(path, O_RDWR | O_NOFOLLOW | O_CLOEXEC);
  if (fd < 0) return errno == ENOENT;
  struct stat st;
  /* The link count checked again once locked: a name added while waiting would lose its bytes */
  bool ok = own_checkpoint_file(fd) && lock_checkpoint(fd) && own_checkpoint_file(fd) && fstat(fd, &st) == 0;
  if (ok) {
    /* Checked again under the lock, through fd: the file read before may have been rewritten */
    size_t len = 0;
    char *buf = read_fd_all(fd, &len);
    if (!buf) ok = false;
    else if (!(len == 0 || cut_header(buf, len, expected_fp)) && !headers_match(buf, expected_fp)) {
      /* Only what reads as a checkpoint (of any version): another file put at its name stays.
         Right before emptying it: still at its name, and no name added meanwhile (a snapshot by
         hard link would lose its bytes) */
      struct stat now;
      ok = looks_like_checkpoint(buf, expected_fp) && lstat(path, &now) == 0 && now.st_dev == st.st_dev && now.st_ino == st.st_ino &&
           now.st_nlink == 1 && own_checkpoint_file(fd) && ftruncate(fd, 0) == 0;
    }
    free(buf);
  }
  close(fd);
  return ok;
}

int tmt_checkpoint_load(const char *path, const char *expected_fp,
                        tmt_mutant_list *mutants, bool reset_on_mismatch) {
  size_t len = 0;
  char *buf = tmt_read_file(path, &len);
  if (!buf) return 0;
  if (len == 0 || cut_header(buf, len, expected_fp)) {
    free(buf);
    return 0;
  }
  /* Every header must be this run's, before any record is applied. A checkpoint of an earlier
     version ("FP\t", records without the end mark) has another fingerprint too. */
  if (!headers_match(buf, expected_fp)) {
    free(buf);
    if (reset_on_mismatch && reset_checkpoint(path, expected_fp)) return 0;
    return -1;
  }
  /* One-based chains, built backwards so a duplicate ID still selects its first mutant.
     An unavailable index is a cache miss, before any record has been applied. */
  size_t count = mutants->count;
  struct checkpoint_slot { size_t head, next; bool restored; };
  struct checkpoint_slot *slots = count ? calloc(count, sizeof(*slots)) : NULL;
  if (!slots) {
    free(buf);
    return 0;
  }
  for (size_t n = count; n > 0; n--) {
    const char *id = mutants->items[n - 1].id;
    size_t bucket = tmt_fnv1a64(id, strlen(id)) % count;
    slots[n - 1].next = slots[bucket].head;
    slots[bucket].head = n;
  }
  char *line = strchr(buf, '\n') + 1;
  while (line && *line) {
    char *nl = strchr(line, '\n');
    if (nl) *nl = '\0';
    if (strncmp(line, "RES\t", 4) == 0) {
      /* A record counts once its mark is written, whatever follows */
      size_t ll = strlen(line);
      bool whole = ll >= 2 && strcmp(line + ll - 2, "\t.") == 0;
      if (whole) line[ll - 2] = '\0';
      char id[32] = {0}, ev[32] = {0}, wit[128] = {0}, to_ev[16] = {0};
      char reason[256] = {0};
      const char *sep = whole ? strchr(line + 4, '\t') : NULL;
      const char *end = sep ? strchr(sep + 1, '\t') : NULL;
      if (end && sep > line + 4 && (size_t)(sep - (line + 4)) < sizeof(id) &&
          sscanf(end + 1, "%31[^\t]\t%127[^\t\n]\t%15[^\t\n]\t%255[^\t\n]", ev, wit, to_ev, reason) >= 3) {
        memcpy(id, line + 4, (size_t)(sep - (line + 4)));
        uint32_t v = 0;
        for (const char *digit = sep + 1; digit < end; digit++) {
          v = tmt_checkpoint_digit(v, (unsigned char)*digit);
        }
        size_t bucket = tmt_fnv1a64(id, strlen(id)) % count;
        for (size_t n = slots[bucket].head; n; n = slots[n - 1].next) {
          tmt_mutant *m = &mutants->items[n - 1];
          if (strcmp(m->id, id)) continue;
          /* Only the last complete record counts, even when it asks for a fresh trial. */
          if (!tmt_checkpoint_reusable(v)) {
            if (slots[n - 1].restored) {
              m->verdict = 0;
              m->evidence[0] = m->sanitizer_detail[0] = m->witness[0] = m->timeout_evidence[0] = '\0';
            }
            break;
          }
          slots[n - 1].restored = true;
          m->verdict = v;
          snprintf(m->evidence, sizeof(m->evidence), "%s", ev);
          snprintf(m->sanitizer_detail, sizeof(m->sanitizer_detail), "%s", strcmp(ev, "sanitizer") == 0 ? reason : "");
          snprintf(m->witness, sizeof(m->witness), "%s", strcmp(wit, "-") ? wit : "");
          snprintf(m->timeout_evidence, sizeof(m->timeout_evidence), "%s", strcmp(to_ev, "-") ? to_ev : "");
          break;
        }
      }
    }
    line = nl ? nl + 1 : NULL;
  }
  free(slots);
  free(buf);
  return 0;
}

/* A checkpoint starts with "FP2\t<fingerprint>"; each record ends with "\t.", so the loader can tell
   it from one cut short by a failed write. */
int tmt_checkpoint_append(const char *path, const char *fp, const tmt_mutant *m) {
  if (!path || !path[0]) return 0;
  int fd = open(path, O_CREAT | O_RDWR | O_APPEND | O_NOFOLLOW | O_CLOEXEC, 0644);
  if (fd < 0) return -1;
  /* One appender at a time, across processes: checking the header and writing it, or a record
     under it, is one step, so two runs started on one empty checkpoint cannot both write */
  bool ok = lock_checkpoint(fd) && own_checkpoint_file(fd);
  struct stat st;
  ok = ok && fstat(fd, &st) == 0;
  bool need_hdr = ok && st.st_size == 0;
  size_t fpl = strlen(fp);
  if (ok && st.st_size > 0) {
    /* A header cut short holds no record yet: write it again. Any other header must be this run's
       (the run loads the file first and stops on a mismatch; this covers a run that wrote since) */
    char head[200];
    size_t want = st.st_size < (off_t)sizeof(head) ? (size_t)st.st_size : sizeof(head);
    ssize_t got = pread(fd, head, want, 0);
    if (got != (ssize_t)want) ok = false;
    else if (want < sizeof(head) && cut_header(head, want, fp)) {
      ok = ftruncate(fd, 0) == 0;
      need_hdr = true;
      st.st_size = 0;
    } else if (want < 5 + fpl || memcmp(head, "FP2\t", 4) != 0 || memcmp(head + 4, fp, fpl) != 0 || head[4 + fpl] != '\n') {
      ok = false;
    }
  }
  /* After a record cut short, start on a line of its own */
  char last = '\n';
  if (ok && !need_hdr && pread(fd, &last, 1, st.st_size - 1) != 1) ok = false;
  tmt_strbuf sb;
  sb_init(&sb);
  if (ok && last != '\n') ok = sb_appendf(&sb, "\n") == 0;
  if (ok && need_hdr) ok = sb_appendf(&sb, "FP2\t%s\n", fp) == 0;
  if (ok) {
    ok = sb_appendf(&sb, "RES\t%s\t%u\t%s\t%s\t%s%s%s\t.\n", m->id, m->verdict,
                    m->evidence[0] ? m->evidence : "replayed", m->witness[0] ? m->witness : "-",
                    m->timeout_evidence[0] ? m->timeout_evidence : "-", m->sanitizer_detail[0] ? "\t" : "",
                    m->sanitizer_detail) == 0;
  }
  if (ok) {
    ssize_t w = write(fd, sb.data, sb.len);
    ok = w >= 0 && (size_t)w == sb.len;
    if (ok && m->verdict == TMT_V_UNEVALUATED) ok = fsync(fd) == 0;
  }
  sb_free(&sb);
  if (close(fd) != 0) ok = false;
  return ok ? 0 : -1;
}
