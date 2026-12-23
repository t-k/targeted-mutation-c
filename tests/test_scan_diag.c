/* Unit tests for scan diagnostics (src/c/scan_diag.c): aggregation, the per-TU record
 * round trip through the work directory, and the text / JSON / stderr renderings.
 * Also covers the util.c helpers that scans rely on: parser-argument resolution and globs.
 *
 * Usage: test_scan_diag <empty scratch dir>
 */
#define _POSIX_C_SOURCE 200809L
#define _XOPEN_SOURCE 700
#ifdef __APPLE__
#define _DARWIN_C_SOURCE
#endif

#include "tmt_internal.h"

#include <assert.h>
#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define BUILD_A 0x1111222233334444ULL
#define BUILD_B 0x5555666677778888ULL

static tmt_site_list make_sites(size_t count, uint32_t parse_errors, const char *const *diags, uint32_t n_diags) {
  tmt_site_list s;
  memset(&s, 0, sizeof(s));
  s.count = count;
  s.parse_errors = parse_errors;
  s.parse_diag_count = n_diags;
  for (uint32_t i = 0; i < n_diags; i++) snprintf(s.parse_diags[i], TMT_SCAN_DIAG_LEN, "%s", diags[i]);
  return s;
}

static int count_occurrences(const char *hay, const char *needle) {
  int n = 0;
  for (const char *p = strstr(hay, needle); p; p = strstr(p + 1, needle)) n++;
  return n;
}

static void write_text(const char *dir, const char *name, const char *body) {
  char path[1400];
  snprintf(path, sizeof(path), "%s/%s", dir, name);
  FILE *fp = fopen(path, "wb");
  assert(fp);
  fputs(body, fp);
  assert(fclose(fp) == 0);
}

static void make_dir(char *out, size_t cap, const char *root, const char *name) {
  snprintf(out, cap, "%s/%s", root, name);
  assert(mkdir(out, 0700) == 0);
}

static int count_records(const char *workdir) {
  char dir[1024];
  snprintf(dir, sizeof(dir), "%s/scan", workdir);
  DIR *d = opendir(dir);
  assert(d);
  int n = 0;
  struct dirent *de;
  while ((de = readdir(d)) != NULL) {
    if (de->d_name[0] != '.') n++;
  }
  closedir(d);
  return n;
}

/* Contents of the only record in <workdir>/scan */
static char *read_sole_record(const char *workdir) {
  char dir[1024];
  snprintf(dir, sizeof(dir), "%s/scan", workdir);
  DIR *d = opendir(dir);
  assert(d);
  char *body = NULL;
  struct dirent *de;
  while ((de = readdir(d)) != NULL) {
    if (de->d_name[0] == '.') continue;
    assert(body == NULL);
    char path[1400];
    snprintf(path, sizeof(path), "%s/%s", dir, de->d_name);
    size_t len = 0;
    body = tmt_read_file(path, &len);
    assert(body);
  }
  closedir(d);
  assert(body);
  return body;
}

static void expect_resolved(const char *prev, const char *arg, const char *want) {
  char out[TMT_PARSE_ARG_RESOLVED_LEN];
  tmt_resolve_parse_arg("/proj", prev, arg, out, sizeof(out));
  if (strcmp(out, want) != 0) {
    fprintf(stderr, "resolve(%s, %s) = %s, want %s\n", prev ? prev : "(none)", arg, out, want);
    abort();
  }
}

/* Relative include paths in --parse-arg are pinned to the project root */
static void test_parse_arg_resolution(void) {
  expect_resolved(NULL, "-Iinc", "-I/proj/inc");
  expect_resolved(NULL, "-I/abs/inc", "-I/abs/inc");
  expect_resolved(NULL, "-I", "-I");
  expect_resolved("-I", "inc", "/proj/inc");
  expect_resolved("-I", "/abs/inc", "/abs/inc");
  expect_resolved(NULL, "-iquotesrc", "-iquote/proj/src");
  expect_resolved("-iquote", "src", "/proj/src");
  expect_resolved(NULL, "-isystemthird", "-isystem/proj/third");
  expect_resolved("-isystem", "third", "/proj/third");
  expect_resolved("-idirafter", "late", "/proj/late");
  expect_resolved(NULL, "-idirafterlate", "-idirafter/proj/late");
  expect_resolved("-include", "cfg.h", "/proj/cfg.h");
  expect_resolved("-imacros", "m.h", "/proj/m.h");
  /* Joined -include / -imacros are prefixes of other options and stay as given */
  expect_resolved(NULL, "-includecfg.h", "-includecfg.h");
  expect_resolved(NULL, "-include-pch", "-include-pch");
  expect_resolved("-include-pch", "pre.pch", "pre.pch");
  expect_resolved(NULL, "-imacrosm.h", "-imacrosm.h");
  /* Sysroot-relative and option-looking values are not project paths */
  expect_resolved(NULL, "-I=/usr/include", "-I=/usr/include");
  expect_resolved("-I", "=/usr/include", "=/usr/include");
  expect_resolved(NULL, "-isystem=inc", "-isystem=inc");
  expect_resolved(NULL, "-I-", "-I-");
  expect_resolved(NULL, "-idirafterlate/x", "-idirafter/proj/late/x");
  /* Not paths: left exactly as given */
  expect_resolved(NULL, "-DX=inc", "-DX=inc");
  expect_resolved("-DX", "inc", "inc");
  expect_resolved(NULL, "-std=c11", "-std=c11");
  expect_resolved("-Iinc", "other", "other");
  expect_resolved(NULL, "inc", "inc");
  /* "-I -I": the second is an option of its own, not the first one's value */
  expect_resolved("-I", "-I", "-I");
  expect_resolved("-I", "-iquote", "-iquote");
}

/* `**` crosses directories; `*` and `?` stay inside one path component */
static void expect_clone_norm(const char *in, const char *want) {
  char out[TMT_CLONE_EXCLUDE_LEN], err[512] = {0};
  int rc = tmt_clone_exclude_normalize(in, out, sizeof(out), err, sizeof(err));
  if (want) {
    if (rc != 0 || strcmp(out, want) != 0) {
      fprintf(stderr, "clone exclusion '%s': rc=%d got '%s' want '%s' (%s)\n", in, rc, rc == 0 ? out : "", want, err);
      assert(0);
    }
  } else {
    if (rc == 0) {
      fprintf(stderr, "clone exclusion '%s' accepted as '%s'\n", in, out);
      assert(0);
    }
    assert(err[0]);
  }
}

/* tmt:ignore directives: text after the "tmt:ignore" tag, matched against one mutant */
static void expect_ignore(const char *after_tag, uint32_t rule, uint32_t col, const char *repl, bool want,
                          const char *reason) {
  char spec[TMT_IGNORE_SPEC_LEN] = "";
  char got_reason[128] = "?";
  bool appended = tmt_ignore_spec_append(spec, sizeof(spec), after_tag);
  bool got = appended && tmt_ignore_spec_match(spec, rule, col, repl, got_reason);
  if (got != want || (want && strcmp(got_reason, reason) != 0)) {
    fprintf(stderr, "ignore '%s' rule %s col %u repl '%s': %d/%d reason '%s'/'%s'\n", after_tag,
            tmt_rule_name(rule), col, repl, got, want, got_reason, reason);
    assert(0);
  }
}

static void expect_covers_all(const char *after_tag, uint32_t col, bool want) {
  char spec[TMT_IGNORE_SPEC_LEN] = "";
  char reason[128];
  bool got = tmt_ignore_spec_append(spec, sizeof(spec), after_tag) && tmt_ignore_spec_covers_all(spec, col, reason);
  if (got != want) {
    fprintf(stderr, "covers_all '%s' col %u: %d/%d\n", after_tag, col, got, want);
    assert(0);
  }
}

#define CB TMT_RULE_CMP_BOUNDARY
#define CN TMT_RULE_CMP_NEGATION
#define IT TMT_RULE_INT_THRESHOLD
#define LC TMT_RULE_LOOP_CONTROL

static void test_ignore_directives(void) {
  /* Bare directives and "*" cover every mutant */
  expect_ignore(" equivalent", CB, 3, "a <= 5", true, "equivalent");
  expect_ignore("", CB, 3, "a <= 5", true, "");
  expect_ignore("[*] why", CN, 3, "a >= 5", true, "why");
  expect_covers_all(" equivalent", 3, true);
  expect_covers_all("[*] why", 3, true);
  expect_covers_all("[*@3]", 3, true);
  expect_covers_all("[*@3]", 4, false);
  expect_covers_all("[comparison-boundary]", 3, false);
  expect_covers_all("[*:a <= 5]", 3, false);
  /* Rule names match whole */
  expect_ignore("[comparison-boundary] why", CB, 3, "a <= 5", true, "why");
  expect_ignore("[comparison-boundary] why", CN, 3, "a >= 5", false, "");
  expect_ignore("[logical-operand]", TMT_RULE_LOGICAL_OP, 3, "a || b", false, "");
  expect_ignore("[logical-operand]", TMT_RULE_LOGICAL_OPERAND, 3, "(!!(a))", true, "");
  expect_ignore("[logical-o]", TMT_RULE_LOGICAL_OP, 3, "a || b", false, "");
  expect_ignore("[comparison-boundary-x]", CB, 3, "a <= 5", false, "");
  expect_ignore("[unknown]", 0, 3, "x", false, "");
  expect_ignore("[unknown-rule]", CB, 4, "x", false, "");
  expect_ignore("[pr-revert]", TMT_RULE_PR_REVERT, 4, "x", true, "");
  expect_ignore("[unknown]", TMT_RULE_PR_REVERT + 1, 4, "x", false, "");
  /* @col: only the site at that 1-based column */
  expect_ignore("[comparison-boundary@19] r", CB, 19, "b < 7", true, "r");
  expect_ignore("[comparison-boundary@19] r", CB, 18, "b < 7", false, "");
  expect_ignore("[comparison-boundary@19] r", CB, 191, "b < 7", false, "");
  expect_ignore("[comparison-boundary@1] r", CB, 19, "b < 7", false, "");
  expect_ignore("[*@19]", IT, 19, "b <= 8", true, "");
  expect_ignore("[*@19]", IT, 10, "a < 4", false, "");
  /* Columns: digits only, at most 9 of them; malformed columns cover nothing */
  expect_ignore("[loop-control@000000019]", LC, 19, "continue", true, "");
  expect_ignore("[loop-control@0000000019]", LC, 19, "continue", false, "");
  expect_ignore("[loop-control@0]", LC, 0, "continue", true, "");
  expect_ignore("[loop-control@9]", LC, 9, "continue", true, "");
  expect_ignore("[loop-control@]", LC, 0, "continue", false, "");
  expect_ignore("[loop-control@x19]", LC, 19, "continue", false, "");
  expect_ignore("[loop-control@19x]", LC, 19, "continue", false, "");
  expect_ignore("[loop-control@-19]", LC, 19, "continue", false, "");
  expect_ignore("[loop-control@A]", LC, 17, "continue", false, ""); /* 'A' - '0' == 17 */
  expect_ignore("[loop-control@2/]", LC, 19, "continue", false, "");
  expect_ignore("[loop-control@1:]", LC, 20, "continue", false, "");
  expect_ignore("[loop-control@/1]", LC, 1, "continue", false, "");
  expect_ignore("[loop-control@:1]", LC, 1, "continue", false, "");
  expect_ignore("[loop-control @ 19 ]", LC, 19, "continue", false, "");
  /* :replacement picks one mutant of the site; blanks do not matter */
  expect_ignore("[integer-threshold:a < 4] equivalent", IT, 10, "a < 4", true, "equivalent");
  expect_ignore("[integer-threshold:a < 4] equivalent", IT, 10, "a < 6", false, "");
  expect_ignore("[integer-threshold:a<4]", IT, 10, "a < 4", true, "");
  expect_ignore("[integer-threshold: a  <  4 ]", IT, 10, "a<4", true, "");
  expect_ignore("[integer-threshold:a < 4]", IT, 10, "a < 44", false, "");
  expect_ignore("[integer-threshold:a < 44]", IT, 10, "a < 4", false, "");
  expect_ignore("[integer-threshold@10:a < 4]", IT, 10, "a < 4", true, "");
  expect_ignore("[integer-threshold@11:a < 4]", IT, 10, "a < 4", false, "");
  expect_ignore("[*:a < 4]", IT, 10, "a < 4", true, "");
  expect_ignore("[integer-threshold:]", IT, 10, "a < 4", false, "");
  expect_ignore("[integer-threshold:]", IT, 10, "", true, "");
  /* Several entries, blanks around them, empty entries */
  expect_ignore("[ integer-threshold@19 , logical-operand ] r", IT, 19, "b <= 8", true, "r");
  expect_ignore("[integer-threshold@19,logical-operand]", IT, 10, "a < 4", false, "");
  expect_ignore("[integer-threshold@19,logical-operand]", TMT_RULE_LOGICAL_OPERAND, 10, "(!!(a))", true, "");
  expect_ignore("[,,comparison-negation,]", CN, 4, "a >= 5", true, "");
  expect_ignore("[comparison-boundary", CB, 4, "x", false, "");
  expect_ignore("[]", CB, 4, "x", false, "");
  expect_ignore("[comparison-boundaryxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxx,loop-control]", LC, 4,
                "continue", true, "");
  /* The reason: no block-comment end, trailing blanks or leading blanks */
  expect_ignore("[loop-control] why */  ", LC, 4, "continue", true, "why");
  expect_ignore(" why*/", LC, 4, "continue", true, "why");
  expect_ignore(" a*/b ", LC, 4, "continue", true, "a*/b");
  expect_ignore(" */", LC, 4, "continue", true, "");
  expect_ignore("*/", LC, 4, "continue", true, "");
  expect_ignore("/", LC, 4, "continue", true, "/");
  expect_ignore(" x/", LC, 4, "continue", true, "x/");
  expect_ignore(" why\t\r", LC, 4, "continue", true, "why");
  expect_ignore("[loop-control]\t \twhy", LC, 4, "continue", true, "why");
  expect_ignore(" a\x7f" "b", LC, 4, "continue", true, "a b");
  expect_ignore(" why \t*/", LC, 4, "continue", true, "why");

  /* Several directives on a site: each mutant takes the reason of the directive that covers it */
  char spec[TMT_IGNORE_SPEC_LEN] = "", reason[128];
  assert(tmt_ignore_spec_append(spec, sizeof(spec), "[comparison-boundary] boundary is equivalent"));
  assert(tmt_ignore_spec_append(spec, sizeof(spec), "[comparison-negation] negation too"));
  assert(tmt_ignore_spec_match(spec, CB, 3, "a <= 5", reason) && strcmp(reason, "boundary is equivalent") == 0);
  assert(tmt_ignore_spec_match(spec, CN, 3, "a >= 5", reason) && strcmp(reason, "negation too") == 0);
  assert(!tmt_ignore_spec_match(spec, IT, 3, "a < 4", reason));
  /* Control characters (the separators among them) in a directive become blanks */
  char ctl[TMT_IGNORE_SPEC_LEN] = "";
  assert(tmt_ignore_spec_append(ctl, sizeof(ctl), "[loop-control\x1f,comparison-boundary] a\x1e" "b"));
  assert(tmt_ignore_spec_match(ctl, CB, 3, "x", reason) && strcmp(reason, "a b") == 0);
  assert(tmt_ignore_spec_match(ctl, LC, 3, "x", reason) && strcmp(reason, "a b") == 0);
  /* A SITE2 record may carry a reason longer than 127 bytes: it is cut to fit */
  for (size_t len = 126; len <= 130; len++) {
    char rec[256] = "*\x1e";
    memset(rec + 2, 'r', len);
    rec[2 + len] = '\0';
    assert(tmt_ignore_spec_match(rec, CB, 3, "x", reason) && strlen(reason) == (len < 127 ? len : 127));
  }
  /* A spec that is full refuses further directives rather than cutting one short */
  char small[16] = "";
  assert(tmt_ignore_spec_append(small, sizeof(small), "[*] 1234567890123") && strlen(small) == 15);
  assert(!tmt_ignore_spec_append(small, sizeof(small), "[*]"));
  assert(strlen(small) == 15);
  char exact[12] = "";
  assert(!tmt_ignore_spec_append(exact, sizeof(exact), "[*] 1234567890"));
  assert(tmt_ignore_spec_append(exact, sizeof(exact), "[*] 123456789") && strlen(exact) == 11);
  assert(!tmt_ignore_spec_append(exact, sizeof(exact), ""));
}

/* The spec a site src[start, end) gets from the directives of src */
static void map_spec(const char *src, const char *site_text, char spec[TMT_IGNORE_SPEC_LEN]) {
  tmt_ignore_map map;
  /* A copy of exactly the file's length, without a terminating NUL, so a sanitizer catches a read
     past the end */
  size_t len = strlen(src);
  char *exact = (char *)malloc(len ? len : 1);
  assert(exact);
  memcpy(exact, src, len);
  assert(tmt_ignore_map_build(exact, len, &map) == 0);
  free(exact);
  const char *at = strstr(src, site_text);
  assert(at);
  spec[0] = '\0';
  tmt_ignore_map_apply(&map, (size_t)(at - src), (size_t)(at - src) + strlen(site_text), spec, TMT_IGNORE_SPEC_LEN);
  tmt_ignore_map_free(&map);
}

static void expect_map(const char *src, const char *site_text, const char *want_spec) {
  char spec[TMT_IGNORE_SPEC_LEN];
  map_spec(src, site_text, spec);
  if (strcmp(spec, want_spec) != 0) {
    fprintf(stderr, "map '%s' site '%s': '%s' want '%s'\n", src, site_text, spec, want_spec);
    assert(0);
  }
}

static void test_ignore_map(void) {
  /* same line, line above (comment only), not the line below, not a code line above */
  expect_map("x = a < 1; // tmt:ignore r\n", "a < 1", "*\x1er");
  expect_map("// tmt:ignore r\nx = a < 1;\n", "a < 1", "*\x1er");
  expect_map("\t  /* tmt:ignore r */  \nx = a < 1;\n", "a < 1", "*\x1er");
  expect_map("x = a < 1;\n// tmt:ignore r\n", "a < 1", "");
  expect_map("y = 0; // tmt:ignore r\nx = a < 1;\n", "a < 1", "");
  expect_map("/* c */ y = 0; // tmt:ignore r\nx = a < 1;\n", "a < 1", "");
  expect_map("// tmt:ignore r\n\nx = a < 1;\n", "a < 1", "");
  /* a site over several lines takes the directives of each */
  expect_map("x = a < 1 &&\n  b < 2; // tmt:ignore[logical-op] r\n", "a < 1 &&\n  b < 2", "logical-op\x1er");
  expect_map("x = a < 1 && // tmt:ignore[logical-op] r\n  b < 2;\n", "a < 1 &&", "logical-op\x1er");
  expect_map("x = a < 1 && // tmt:ignore[logical-op] r\n  b < 2;\n", "b < 2", "");
  /* the first tag of a comment only, the whole comment */
  expect_map("x = a < 1; // tmt:ignore[*] about tmt:ignore\n", "a < 1", "*\x1e" "about tmt:ignore");
  expect_map("x = a < 1; /* tmt:ignore[a] p */ /* tmt:ignore[b] q */\n", "a < 1", "a\x1ep\x1f" "b\x1eq");
  expect_map("/* tmt:ignore r\n   more */\nx = a < 1;\n", "a < 1", "*\x1er    more");
  expect_map("/* x\n tmt:ignore r */ y = a < 1;\n", "a < 1", "*\x1er");
  expect_map("/* tmt:ignore r", "tmt", "*\x1er");
  /* literals hold no comments */
  expect_map("s = \"// tmt:ignore\"; x = a < 1;\n", "a < 1", "");
  expect_map("s = \"x\\\n// tmt:ignore\";\nx = a < 1;\n", "a < 1", "");
  expect_map("c = '\"'; x = a < 1; // tmt:ignore r\n", "a < 1", "*\x1er");
  expect_map("s = \"\\\"\"; x = a < 1; // tmt:ignore r\n", "a < 1", "*\x1er");
  expect_map("s = \"unterminated\nx = a < 1; // tmt:ignore r\n", "a < 1", "*\x1er");
  expect_map("c = u8'a'; x = a < 1; // tmt:ignore r\n", "a < 1", "*\x1er");
  expect_map("c = u8'\"'; x = a < 1; // tmt:ignore r\n", "a < 1", "*\x1er");
  /* the tail of a spliced string is code: the comment after it does not reach the next line */
  expect_map("s = \"a\\\nb\" /* tmt:ignore r */\nx = a < 1;\n", "a < 1", "");
  expect_map("s = \"a\\\nb\"\n/* tmt:ignore r */\nx = a < 1;\n", "a < 1", "*\x1er");
  /* CRLF, form feed and vertical tab are blanks */
  expect_map("/* tmt:ignore r */\r\nx = a < 1;\r\n", "a < 1", "*\x1er");
  expect_map("/* tmt:ignore r */\f\v\t \nx = a < 1;\n", "a < 1", "*\x1er");
  /* comments before and after; a '*' or '/' inside a block comment does not end it */
  expect_map("// first\nx = a < 1; // tmt:ignore r\n", "a < 1", "*\x1er");
  expect_map("/* first */ y = 0;\nx = a < 1; /* tmt:ignore r */\n", "a < 1", "*\x1er");
  expect_map("x = a < 1; /* a*b/c tmt:ignore r */\n", "a < 1", "*\x1er");
  expect_map("// tmt:ignore p\ny = 0;\nx = a < 1; // tmt:ignore r\n", "a < 1", "*\x1er");
  expect_map("x = a < 1; /* tmt:ignore r */", "a < 1", "*\x1er");
  expect_map("x = a < 1; // tmt:ignore r", "a < 1", "*\x1er");
  expect_map("x = 'a", "x", "");
  /* files that end inside a comment, a literal or a number (read with a sanitizer: nothing past
     the end) */
  static const char *const tails[] = {
    "x = a < 1 /", "x = a < 1; //", "x = a < 1; /*", "x = a < 1; /* a *", "x = a < 1; \"a\\",
    "x = a < 1; '\\", "x = a < 1; \"", "x = a < 1; 1'", "x = a < 1; s = \"x\\\n", "x = a < 1; u8",
    "x = a < 1; /* tmt:ignore", "x = a < 1; // tmt:ignore", "x = a < 1; /*tmt:ignore r*",
  };
  for (size_t t = 0; t < sizeof(tails) / sizeof(tails[0]); t++) {
    char got[TMT_IGNORE_SPEC_LEN];
    map_spec(tails[t], "a < 1", got);
    bool tagged = strstr(tails[t], "tmt:ignore") != NULL;
    if (tagged != (got[0] != '\0')) {
      fprintf(stderr, "tail '%s': spec '%s'\n", tails[t], got);
      assert(0);
    }
  }
  expect_map("x = a < 1; /*tmt:ignore r*", "a < 1", "*\x1er*");
  /* a string over two lines marks both as code; a directive after it on its last line stays there */
  expect_map("s = \"a\\\nb\\\nc\" /* tmt:ignore r */\nx = a < 1;\n", "a < 1", "");
  expect_map("s = \"a\\\n\" /* tmt:ignore r */\nx = a < 1;\n", "a < 1", "");
  /* an unterminated literal ends at its line: the next line can be a comment line */
  expect_map("s = \"abc\n/* tmt:ignore r */\nx = a < 1;\n", "a < 1", "*\x1er");
  /* a '*' right after a blank or an identifier starts no comment */
  expect_map("  *p = 0; /* tmt:ignore r */\nx = a < 1;\n", "a < 1", "");
  /* digit separators and exponents are part of the number */
  expect_map("x = a < 1'000; // tmt:ignore r\n", "a < 1'000", "*\x1er");
  expect_map("x = a < 0x1'F; // tmt:ignore r\n", "a < 0x1'F", "*\x1er");
  expect_map("x = a < 1e+5'0; // tmt:ignore r\n", "a < 1e", "*\x1er");
  expect_map("x = a < .5'0; // tmt:ignore r\n", "a < .5", "*\x1er");
  /* a line comment continued by a backslash covers the next line too */
  /* line splices are removed before anything else, as the compiler does */
  expect_map("// tmt:ignore r \\\nstill comment\nx = a < 1;\n", "a < 1", "*\x1er still comment");
  /* a splice in a string keeps the next line in the string, also with CRLF and with a blank
     before the newline (a clang extension) */
  expect_map("s = \"a\\\r\n// tmt:ignore r\"; x = a < 1;\n", "a < 1", "");
  expect_map("s = \"a\\ \n// tmt:ignore r\"; x = a < 1;\n", "a < 1", "");
  /* two backslashes before a newline: the second one splices */
  expect_map("s = \"a\\\\\n// tmt:ignore r\"; x = a < 1;\n", "a < 1", "");
  /* a splice inside the comment markers */
  expect_map("x = a < 1; /\\\n/ tmt:ignore r\n", "a < 1", "*\x1er");
  expect_map("x = a < 1; /\\\n* tmt:ignore r *\\\n/ y = 0;\nz = b < 2;\n", "b < 2", "");
  expect_map("x = a < 1; /\\\n* tmt:ignore r *\\\n/ y = 0;\nz = b < 2;\n", "a < 1", "*\x1er");
  /* C23 numbers with a '.', an exponent and digit separators: no character literal starts */
  expect_map("return x < 1.e0'0; // tmt:ignore r\n", "x < 1.e0'0", "*\x1er");
  expect_map("return x < 0x1.p0'0; // tmt:ignore r\n", "x < 0x1.p0'0", "*\x1er");
  expect_map("return x < .5e-1'0; // tmt:ignore r\n", "x < .5e-1'0", "*\x1er");
  expect_map("return x < 1e+1'0; // tmt:ignore r\n", "x < 1e+1'0", "*\x1er");
  /* a non-ASCII letter inside a number (stringified by a macro) */
  expect_map("s = STR(1\xc3\xa9'0); x = a < 1; // tmt:ignore r\n", "a < 1", "*\x1er");
  /* a ' after a number that is not followed by a digit or letter starts a character literal */
  expect_map("c = 1'+'; x = a < 1; // tmt:ignore r\n", "a < 1", "*\x1er");
  /* form feed and vertical tab inside a splice still splice (clang) */
  expect_map("s = \"a\\\f\n// tmt:ignore r\"; x = a < 1;\n", "a < 1", "");
  expect_map("s = \"a\\\v\n// tmt:ignore r\"; x = a < 1;\n", "a < 1", "");
  /* a file ending in a bare backslash */
  expect_map("x = a < 1; // tmt:ignore r\\", "a < 1", "*\x1er\\");
  /* an empty continuation line: the comment ends on line 2, which has no code */
  expect_map("// tmt:ignore r\\\n\nx = a < 1;\n", "a < 1", "*\x1er");
  /* the tag may come after a long comment text */
  {
    char text[2200];
    memcpy(text, "/* ", 3);
    memset(text + 3, 'd', 2000);
    snprintf(text + 2003, sizeof(text) - 2003, " tmt:ignore r */\nx = a < 1;\n");
    char got[TMT_IGNORE_SPEC_LEN];
    map_spec(text, "a < 1", got);
    assert(strcmp(got, "*\x1er") == 0);
  }
  /* a full spec drops the directives that do not fit, and keeps later ones that do: items of
     2 + 127 and 2 + 124 bytes with a separator need 256 bytes, one more than fits */
  {
    char text[800], r1[128], r2[128], r3[16];
    memset(r1, 'a', 127); r1[127] = '\0';
    memset(r2, 'b', 124); r2[124] = '\0';
    memset(r3, 'c', 10); r3[10] = '\0';
    char got[TMT_IGNORE_SPEC_LEN];
    snprintf(text, sizeof(text), "x = a < 1; /* tmt:ignore %s */ /* tmt:ignore %s */ /* tmt:ignore %s */\n", r1, r2, r3);
    map_spec(text, "a < 1", got);
    assert(strlen(got) == (2 + 127) + 1 + (2 + 10));
    r2[123] = '\0';
    snprintf(text, sizeof(text), "x = a < 1; /* tmt:ignore %s */ /* tmt:ignore %s */\n", r1, r2);
    map_spec(text, "a < 1", got);
    assert(strlen(got) == TMT_IGNORE_SPEC_LEN - 1);
  }
  char big[600];
  snprintf(big, sizeof(big), "x = a < 1; /* tmt:ignore %0100d */ /* tmt:ignore %0100d */ /* tmt:ignore %0100d */\n",
           1, 2, 3);
  char spec[TMT_IGNORE_SPEC_LEN];
  map_spec(big, "a < 1", spec);
  assert(strlen(spec) == 2 * (2 + 100) + 1);
  /* an empty file has one line and no directive */
  tmt_ignore_map map;
  assert(tmt_ignore_map_build("", 0, &map) == 0 && map.nlines == 1 && map.ndir == 0);
  tmt_ignore_map_free(&map);
}

static void test_expr_mentions_bound(void) {
  static const struct { const char *expr; bool want; } cases[] = {
    { "i < n", true }, { "j <= 3", true }, { "k > 0", true },
    { "idx < count", true }, { "pos >= buf->len", true }, { "off + 4 <= total_size", true },
    { "x < s.capacity", true }, { "n_items > 0", true }, { "num_rows == 0", true },
    { "a < sizeof(buf)", true }, { "LEN < 3", true }, { "BufLen > 0", true },
    { "x > 10", false }, { "a < b", false }, { "flag != 0", false }, { "temperature > 30", false },
    { "ii < 3", false }, { "in < 3", false }, { "index2 < 3", false }, { "nx < 3", false },
    { "1u < x", false }, { "x < 10n", false }, { "", false },
    { "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaalen < 3", true },
    { "n_ < 3", false }, { "n_x < 3", true }, { "num_ < 3", false }, { "num_x < 3", true }, { "num_xy < 3", true },
    { "_i < 3", false }, { "sizeo < 3", false }, { "1u < len", true }, { "0x1fend < 3", false }, { "pr_end", true },
    { "n", true }, { "_len", true }, { "endx", false }, { "end", true }, { "len_", false },
  };
  for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
    bool got = tmt_expr_mentions_bound(cases[i].expr);
    if (got != cases[i].want) {
      fprintf(stderr, "bound '%s': %d/%d\n", cases[i].expr, got, cases[i].want);
      assert(0);
    }
  }
}

static void test_expr_mentions_limit(void) {
  static const struct { const char *expr; bool want; } cases[] = {
    { "cap > SIZE_MAX - sizeof(femu_arena_chunk_t)", true }, { "wire_bytes.len > (size_t)UINT32_MAX", true },
    { "(uint64_t)size > FEMU_ARENA_MAX_TOTAL_BYTES", true }, { "n < INT_MAX", true }, { "x <= MAX", true },
    { "(uint64_t)size > 1099511627776", true }, { "x > 2147483648", true }, { "x > 2147483647", false },
    { "x >= 0xFFFFFFFF", true }, { "x >= 0x7fffffff", false }, { "x < 4294967296ULL", true }, { "x < 0x80000000u", true },
    { "x > 10", false }, { "i < n", false }, { "max_len > 3", false }, { "MaxLen > 3", false }, { "x < MAXIMUM", true },
    { "x < LIMIT", false }, { "x < MIN", false }, { "x < 1e10", false }, { "x < 3.0e12", false }, { "", false },
    { "var2147483648 < 3", false }, { "x < 99999999999999999999999", true }, { "a_MAX_b < 3", false },
    /* In the literal's base: octal 03000000000 is 402653184, 020000000000 is 2^31 */
    { "x > 03000000000", false }, { "x >= 020000000000", true }, { "x >= 017777777777", false },
    { "x > 0b10000000000000000000000000000000", true }, { "x > 0b1111111111111111111111111111111", false },
    { "x < 0", false }, { "x < 09999999999", false },
    /* C23 digit separators */
    { "n >= 0xffff'ffffu", true }, { "n > 2'147'483'648", true }, { "n > 2'147'483'647", false }, { "c == '1' && n < 3", false },
    /* The digits after a point are a fraction */
    { "x < .2147483648", false }, { "x < .5e10", false }, { "x < 1.2147483648", false },
    /* A name of three letters or fewer, and MAX at the very end */
    { "x < MA", false }, { "x < AMAX", true },
    /* Comments and literals are not read */
    { "x < /* unrelated to SIZE_MAX */ 10", false }, { "x < 10 // not 4294967296", false },
    { "s == \"SIZE_MAX\"", false }, { "c == '\\'' && n < 3", false }, { "s == \"a\\\"MAX\" && n < 3", false },
    { "/* c */ x < SIZE_MAX", true }, { "x < /* unterminated SIZE_MAX", false },
  };
  for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
    bool got = tmt_expr_mentions_limit(cases[i].expr);
    if (got != cases[i].want) {
      fprintf(stderr, "limit '%s': %d/%d\n", cases[i].expr, got, cases[i].want);
      assert(0);
    }
  }
}

static void test_clone_excludes(void) {
  expect_clone_norm("build/fuzz", "build/fuzz");
  expect_clone_norm("./build//fuzz/", "build/fuzz");
  expect_clone_norm("a/./b", "a/b");
  expect_clone_norm(".claude/worktrees", ".claude/worktrees");
  expect_clone_norm("x", "x");
  expect_clone_norm("..x/y..", "..x/y..");          /* only a whole ".." component escapes */
  expect_clone_norm("dir with space/*", "dir with space/*"); /* literal, not a glob */
  expect_clone_norm("", NULL);
  expect_clone_norm(".", NULL);
  expect_clone_norm("./", NULL);
  expect_clone_norm("//", NULL);
  expect_clone_norm("/abs/path", NULL);
  expect_clone_norm("..", NULL);
  expect_clone_norm("a/../b", NULL);
  expect_clone_norm("a/..", NULL);
  expect_clone_norm("a\tb", NULL);
  expect_clone_norm("a\x7f", NULL);
  expect_clone_norm("a\x1f", NULL);
  expect_clone_norm("a ~", "a ~");                    /* 0x20 and 0x7e are printable */
  expect_clone_norm("ab/cd", "ab/cd");                /* two-byte components other than ".." */
  expect_clone_norm("a./.b", "a./.b");
  {
    char longp[TMT_CLONE_EXCLUDE_LEN + 8];
    memset(longp, 'a', sizeof(longp) - 1);
    longp[sizeof(longp) - 1] = '\0';
    expect_clone_norm(longp, NULL);
    longp[TMT_CLONE_EXCLUDE_LEN - 1] = '\0'; /* 255 bytes: fits */
    char out[TMT_CLONE_EXCLUDE_LEN], err[512];
    assert(tmt_clone_exclude_normalize(longp, out, sizeof(out), err, sizeof(err)) == 0);
    assert(strlen(out) == TMT_CLONE_EXCLUDE_LEN - 1);
    longp[TMT_CLONE_EXCLUDE_LEN] = '\0'; /* 256 bytes: one too many */
    longp[TMT_CLONE_EXCLUDE_LEN - 1] = 'a';
    expect_clone_norm(longp, NULL);
    /* the separator counts: "a/" + 253 bytes fits, "a/" + 254 bytes does not */
    char sep[TMT_CLONE_EXCLUDE_LEN + 8];
    sep[0] = 'a';
    sep[1] = '/';
    memset(sep + 2, 'b', 253);
    sep[255] = '\0';
    assert(tmt_clone_exclude_normalize(sep, out, sizeof(out), err, sizeof(err)) == 0);
    assert(strcmp(out, sep) == 0);
    sep[255] = 'b';
    sep[256] = '\0';
    expect_clone_norm(sep, NULL);
  }

  const char ex[3][TMT_CLONE_EXCLUDE_LEN] = { "build/fuzz", ".git", "tools/oracle/target" };
  assert(tmt_clone_exclude_relation("build", ex, 3, false) == TMT_CLONE_DESCEND);
  assert(tmt_clone_exclude_relation("build/fuzz", ex, 3, false) == TMT_CLONE_SKIP);
  assert(tmt_clone_exclude_relation("build/fuzz/corpus/1", ex, 3, false) == TMT_CLONE_SKIP);
  assert(tmt_clone_exclude_relation("build/fuzzer", ex, 3, false) == TMT_CLONE_KEEP);   /* sibling sharing a prefix */
  assert(tmt_clone_exclude_relation("build/obj", ex, 3, false) == TMT_CLONE_KEEP);
  assert(tmt_clone_exclude_relation("buil", ex, 3, false) == TMT_CLONE_KEEP);
  assert(tmt_clone_exclude_relation("builds", ex, 3, false) == TMT_CLONE_KEEP);
  assert(tmt_clone_exclude_relation(".git", ex, 3, false) == TMT_CLONE_SKIP);
  assert(tmt_clone_exclude_relation(".gitignore", ex, 3, false) == TMT_CLONE_KEEP);
  assert(tmt_clone_exclude_relation("tools", ex, 3, false) == TMT_CLONE_DESCEND);
  assert(tmt_clone_exclude_relation("tools/oracle", ex, 3, false) == TMT_CLONE_DESCEND);
  assert(tmt_clone_exclude_relation("tools/oracle/src", ex, 3, false) == TMT_CLONE_KEEP);
  assert(tmt_clone_exclude_relation("src/main.c", ex, 3, false) == TMT_CLONE_KEEP);
  assert(tmt_clone_exclude_relation("src/main.c", ex, 0, false) == TMT_CLONE_KEEP);
  /* only the first count entries count */
  assert(tmt_clone_exclude_relation("tools/oracle/target", ex, 2, false) == TMT_CLONE_KEEP);
  assert(tmt_clone_exclude_relation("tools", ex, 2, false) == TMT_CLONE_KEEP);
  assert(tmt_clone_exclude_relation(".git", ex, 1, false) == TMT_CLONE_KEEP);
  /* an exclusion of the parent wins over a deeper one listed later */
  const char nested[2][TMT_CLONE_EXCLUDE_LEN] = { "a/b/c", "a" };
  assert(tmt_clone_exclude_relation("a", nested, 2, false) == TMT_CLONE_SKIP);
  assert(tmt_clone_exclude_relation("a/b", nested, 2, false) == TMT_CLONE_SKIP);
  /* A case-insensitive volume: "BUILD/Fuzz" names build/fuzz */
  assert(tmt_clone_exclude_relation("BUILD/Fuzz", ex, 3, false) == TMT_CLONE_KEEP);
  assert(tmt_clone_exclude_relation("BUILD/Fuzz", ex, 3, true) == TMT_CLONE_SKIP);
  assert(tmt_clone_exclude_relation("Build", ex, 3, true) == TMT_CLONE_DESCEND);
  assert(tmt_clone_exclude_relation("BUILD/Fuzzer", ex, 3, true) == TMT_CLONE_KEEP);
}

static void expect_flag(const char *flag, int cls, int nval, bool narrow) {
  int got_n = -1;
  int got = tmt_cc_flag_class(flag, &got_n);
  if (got != cls || got_n != nval || tmt_cc_flag_conservative(flag) != narrow) {
    fprintf(stderr, "flag '%s': class %d/%d values %d/%d narrow %d/%d\n", flag, got, cls, got_n, nval,
            tmt_cc_flag_conservative(flag), narrow);
    assert(0);
  }
}

static void test_cc_flags(void) {
  /* the pre-0.4 set: still parsed, and the narrow fallback */
  expect_flag("-I", TMT_CCF_PARSE, 1, true);
  expect_flag("-Iinclude", TMT_CCF_PARSE, 0, true);
  expect_flag("-D", TMT_CCF_PARSE, 1, true);
  expect_flag("-DX=1", TMT_CCF_PARSE, 0, true);
  expect_flag("-U", TMT_CCF_PARSE, 1, true);
  expect_flag("-UX", TMT_CCF_PARSE, 0, true);
  expect_flag("-std=c11", TMT_CCF_PARSE, 0, true);
  expect_flag("-isysroot", TMT_CCF_PARSE, 1, true);
  expect_flag("-isystem", TMT_CCF_PARSE, 1, true);
  expect_flag("-iquote", TMT_CCF_PARSE, 1, true);
  expect_flag("-include", TMT_CCF_PARSE, 1, true);
  expect_flag("-imacros", TMT_CCF_PARSE, 1, true);
  expect_flag("-idirafter", TMT_CCF_PARSE, 1, true);
  expect_flag("-pthread", TMT_CCF_PARSE, 0, true);
  /* newly forwarded: language mode, extensions, types, target, preprocessor */
  expect_flag("-fms-extensions", TMT_CCF_PARSE, 0, false);
  expect_flag("-fshort-enums", TMT_CCF_PARSE, 0, false);
  expect_flag("-funsigned-char", TMT_CCF_PARSE, 0, false);
  expect_flag("-fblocks", TMT_CCF_PARSE, 0, false);
  expect_flag("-x", TMT_CCF_PARSE, 1, false);
  expect_flag("-nostdinc", TMT_CCF_PARSE, 0, false);
  expect_flag("-nostdlibinc", TMT_CCF_PARSE, 0, false);
  expect_flag("-ffreestanding", TMT_CCF_PARSE, 0, false);
  expect_flag("-O2", TMT_CCF_PARSE, 0, true);   /* kept by the narrow rescan: __OPTIMIZE__ */
  expect_flag("-O0", TMT_CCF_PARSE, 0, true);
  expect_flag("-Os", TMT_CCF_PARSE, 0, true);
  expect_flag("-mavx2", TMT_CCF_PARSE, 0, false);
  expect_flag("-march=native", TMT_CCF_PARSE, 0, false);
  expect_flag("-fsanitize=address", TMT_CCF_PARSE, 0, false);
  expect_flag("-Wp,-D_FORTIFY_SOURCE=2", TMT_CCF_PARSE, 0, false);
  expect_flag("-Xpreprocessor", TMT_CCF_PARSE, 1, false);
  expect_flag("--sysroot", TMT_CCF_PARSE, 1, false);
  expect_flag("--sysroot=/sdk", TMT_CCF_PARSE, 0, false);
  expect_flag("-F", TMT_CCF_PARSE, 1, false);
  expect_flag("-F/Library/Frameworks", TMT_CCF_PARSE, 0, false);
  expect_flag("-iframework", TMT_CCF_PARSE, 1, false);
  expect_flag("-gcc-toolchain", TMT_CCF_PARSE, 1, false); /* not debug info */
  expect_flag("-undef", TMT_CCF_PARSE, 0, false);         /* not the linker's -u */
  expect_flag("-ansi", TMT_CCF_PARSE, 0, false);          /* not -A */
  expect_flag("-target", TMT_CCF_PARSE, 1, false);
  /* instrumented compile only */
  expect_flag("-g", TMT_CCF_COMPILE, 0, false);
  expect_flag("-gdwarf-4", TMT_CCF_COMPILE, 0, false);
  expect_flag("-Xclang", TMT_CCF_COMPILE, 1, false);
  expect_flag("-mllvm", TMT_CCF_COMPILE, 1, false);
  expect_flag("-include-pch", TMT_CCF_COMPILE, 1, false);
  expect_flag("-flto=thin", TMT_CCF_COMPILE, 0, false);
  expect_flag("-fprofile-instr-generate", TMT_CCF_COMPILE, 0, false);
  expect_flag("-fcoverage-mapping", TMT_CCF_COMPILE, 0, false);
  expect_flag("-fplugin=x.so", TMT_CCF_COMPILE, 0, false);
  expect_flag("-fdiagnostics-color=always", TMT_CCF_COMPILE, 0, false);
  expect_flag("-fcolor-diagnostics", TMT_CCF_COMPILE, 0, false);
  expect_flag("-fmax-errors=5", TMT_CCF_COMPILE, 0, false);
  expect_flag("-save-temps=obj", TMT_CCF_COMPILE, 0, false);
  expect_flag("-pipe", TMT_CCF_COMPILE, 0, false);
  expect_flag("--param", TMT_CCF_COMPILE, 1, false);
  expect_flag("--param=max-inline-insns-single=1000", TMT_CCF_COMPILE, 0, false);
  expect_flag("-B", TMT_CCF_COMPILE, 1, false);
  expect_flag("-B/opt/bin", TMT_CCF_COMPILE, 0, false);
  expect_flag("-Wa,--noexecstack", TMT_CCF_COMPILE, 0, false);
  expect_flag("-Xarch_arm64", TMT_CCF_PARSE, 1, false);   /* libclang applies -Xarch_<arch> <flag> */
  expect_flag("-resource-dir", TMT_CCF_PARSE, 1, false);
  expect_flag("-working-directory", TMT_CCF_PARSE, 1, false);
  expect_flag("-cxx-isystem", TMT_CCF_PARSE, 1, false);
  expect_flag("-Xanalyzer", TMT_CCF_COMPILE, 1, false);
  expect_flag("-wrapper", TMT_CCF_COMPILE, 1, false);
  expect_flag("-dumpbase", TMT_CCF_DROP, 1, false);
  expect_flag("-dumpdir", TMT_CCF_DROP, 1, false);
  /* dropped: output, dependencies, linking, warnings */
  expect_flag("-o", TMT_CCF_DROP, 1, false);
  expect_flag("-c", TMT_CCF_DROP, 0, false);
  expect_flag("-MF", TMT_CCF_DROP, 1, false);
  expect_flag("-MT", TMT_CCF_DROP, 1, false);
  expect_flag("-MQ", TMT_CCF_DROP, 1, false);
  expect_flag("-MP", TMT_CCF_DROP, 0, false);
  expect_flag("-Werror", TMT_CCF_DROP, 0, false);
  expect_flag("-Wall", TMT_CCF_DROP, 0, false);
  expect_flag("-Wno-unused", TMT_CCF_PARSE, 0, false);
  expect_flag("-w", TMT_CCF_PARSE, 0, false);
  expect_flag("-pedantic-errors", TMT_CCF_DROP, 0, false);
  expect_flag("-Wl,-rpath,/x", TMT_CCF_DROP, 0, false);
  expect_flag("-Xlinker", TMT_CCF_DROP, 1, false);
  expect_flag("-lm", TMT_CCF_DROP, 0, false);
  expect_flag("-l", TMT_CCF_DROP, 1, false);
  expect_flag("-L/usr/lib", TMT_CCF_DROP, 0, false);
  expect_flag("-L", TMT_CCF_DROP, 1, false);
  expect_flag("-framework", TMT_CCF_DROP, 1, false);
  expect_flag("-shared", TMT_CCF_DROP, 0, false);
  expect_flag("-static-libgcc", TMT_CCF_DROP, 0, false);
  expect_flag("-nostdlib", TMT_CCF_DROP, 0, false);
  expect_flag("-fuse-ld=lld", TMT_CCF_DROP, 0, false);
  expect_flag("-rdynamic", TMT_CCF_DROP, 0, false);
  expect_flag("-v", TMT_CCF_DROP, 0, false);
  expect_flag("-###", TMT_CCF_DROP, 0, false);
}

static void test_glob(void) {
  static const struct { const char *pattern, *text; bool want; } cases[] = {
    { "", "", true }, { "", "a", false }, { "a", "", false },
    { "src/a.c", "src/a.c", true }, { "src/a.c", "src/a.cc", false }, { "src/a.cc", "src/a.c", false },
    { "*.c", "a.c", true }, { "*.c", ".c", true }, { "*.c", "a.h", false },
    { "*.c", "src/a.c", false }, { "src/*.c", "src/a.c", true }, { "src/*.c", "src/sub/a.c", false },
    { "src/*", "src/", true }, { "*", "", true }, { "*", "a/b", false },
    { "a*", "a", true }, { "a*b", "ab", true }, { "a*b", "axxb", true }, { "a*b", "axxbc", false },
    { "a*b*c", "abc", true }, { "a*b*c", "aXbYc", true }, { "a*b*c", "aXbY", false },
    { "?.c", "a.c", true }, { "?.c", ".c", false }, { "?.c", "ab.c", false }, { "a?c", "a/c", false },
    { "?", "", false }, { "??", "ab", true }, { "??", "a", false },
    { "**", "", true }, { "**", "a/b/c.c", true }, { "**/", "anything", true },
    { "**/*.c", "a.c", true }, { "**/*.c", "src/a.c", true }, { "**/*.c", "src/sub/a.c", true },
    { "**/*.c", "src/sub/a.h", false }, { "src/**", "src/a/b.c", true }, { "src/**", "lib/a.c", false },
    { "src/**/a.c", "src/a.c", true }, { "src/**/a.c", "src/x/y/a.c", true }, { "src/**/a.c", "src/x/b.c", false },
    { "***/a.c", "x/a.c", true }, { "a**b", "a/x/b", true }, { "a**b", "a/x/c", false },
    { "**a", "bba", true }, { "**a", "b/a/c", false },
  };
  for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
    if (tmt_glob_match(cases[i].pattern, cases[i].text) != cases[i].want) {
      fprintf(stderr, "glob(%s, %s) != %d\n", cases[i].pattern, cases[i].text, cases[i].want);
      abort();
    }
  }

  /* Many stars against a near miss: exponential for plain backtracking, bounded here */
  char pattern[200], text[200];
  size_t pn = 0;
  for (int i = 0; i < 40; i++) { pattern[pn++] = '*'; pattern[pn++] = 'a'; }
  pattern[pn++] = 'b';
  pattern[pn] = '\0';
  memset(text, 'a', 120);
  text[120] = '\0';
  assert(!tmt_glob_match(pattern, text));
  text[119] = 'b';
  assert(tmt_glob_match(pattern, text));
  /* A long pattern needs the heap bitmap: (81 + 1) * (120 + 1) bits is more than the stack one holds */
  assert(strlen(pattern) == 81);

  /* Oversized inputs are not paths */
  char *huge = malloc(8194);
  assert(huge);
  memset(huge, 'a', 8193);
  huge[8193] = '\0';
  assert(!tmt_glob_match("*", huge));
  assert(!tmt_glob_match(huge, huge));
  /* ...even when the pattern alone is oversized and would otherwise match */
  memset(huge, '*', 8193);
  assert(!tmt_glob_match(huge, "a"));
  memset(huge, 'a', 8193);
  huge[8192] = '\0';
  assert(tmt_glob_match("*", huge));
  assert(tmt_glob_match(huge, huge));
  free(huge);
}

static void test_argument_joining(void) {
  tmt_scan_summary sum;
  memset(&sum, 0, sizeof(sum));
  tmt_site_list clean = make_sites(0, 0, NULL, 0);
  const char *args[] = { "-Iinc", "-DX=1", "-std=c11" };
  tmt_scan_summary_add(&sum, "a.c", &clean, args, 3);
  assert(strcmp(sum.parser_args, "-Iinc -DX=1 -std=c11") == 0);
  assert(strcmp(sum.args_file, "a.c") == 0);

  /* Control characters never reach the report */
  memset(&sum, 0, sizeof(sum));
  const char *dirty[] = { "-DA=\x1b[31m" };
  tmt_scan_summary_add(&sum, "b\n.c", &clean, dirty, 1);
  for (const char *p = sum.parser_args; *p; p++) assert((unsigned char)*p >= 0x20 && *p != 0x7f);
  for (const char *p = sum.args_file; *p; p++) assert((unsigned char)*p >= 0x20);

  /* Truncation boundary of the 1024-byte buffer: 511 + 1 + L + 5 reaches the cap at L = 507 */
  char first[512], fits[507], over[508];
  memset(first, 'a', 511); first[511] = '\0';
  memset(fits, 'b', 506); fits[506] = '\0';
  memset(over, 'c', 507); over[507] = '\0';
  const char *ok_args[] = { first, fits };
  memset(&sum, 0, sizeof(sum));
  tmt_scan_summary_add(&sum, "a.c", &clean, ok_args, 2);
  assert(strlen(sum.parser_args) == 511 + 1 + 506);
  assert(sum.parser_args[511] == ' ' && sum.parser_args[512] == 'b');
  const char *cut_args[] = { first, over, "-never" };
  memset(&sum, 0, sizeof(sum));
  tmt_scan_summary_add(&sum, "a.c", &clean, cut_args, 3);
  assert(strlen(sum.parser_args) == 511 + 4);
  assert(strcmp(sum.parser_args + 511, " ...") == 0);
}

/* A multi-byte character cut by the buffer limit is dropped whole */
static void test_utf8_truncation(void) {
  for (int tail_bytes = 1; tail_bytes <= 3; tail_bytes++) {
    /* TMT_SCAN_DIAG_LEN - 1 bytes fit: pad so that exactly tail_bytes of U+1F600 (4 bytes) fit */
    char text[TMT_SCAN_DIAG_LEN + 16];
    size_t pad = TMT_SCAN_DIAG_LEN - 1 - (size_t)tail_bytes;
    memset(text, 'a', pad);
    memcpy(text + pad, "\xf0\x9f\x98\x80", 5);
    const char *diags[] = { text };
    tmt_site_list bad = make_sites(0, 1, diags, 1);
    /* make_sites already truncated at the byte limit; the summary must not keep the fragment */
    assert(strlen(bad.parse_diags[0]) == TMT_SCAN_DIAG_LEN - 1);
    tmt_scan_summary sum;
    memset(&sum, 0, sizeof(sum));
    tmt_scan_summary_add(&sum, "a.c", &bad, NULL, 0);
    assert(sum.diag_count == 1);
    assert(strlen(sum.diags[0]) == pad);
    assert(sum.diags[0][pad - 1] == 'a');
  }
  /* Complete characters of every length at the very end are kept */
  const char *whole[] = { "x\xc3\xa9", "x\xdf\xbf", "x\xe3\x81\x82", "x\xe0\xa0\x80", "x\xef\xbc\x81",
                          "x\xf0\x9f\x98\x80", "plain" };
  for (size_t i = 0; i < sizeof(whole) / sizeof(whole[0]); i++) {
    const char *diags[] = { whole[i] };
    tmt_site_list bad = make_sites(0, 1, diags, 1);
    tmt_scan_summary sum;
    memset(&sum, 0, sizeof(sum));
    tmt_scan_summary_add(&sum, "a.c", &bad, NULL, 0);
    assert(strcmp(sum.diags[0], whole[i]) == 0);
  }
  /* A two-byte and a three-byte character cut after their first byte(s) */
  const char *cut[] = { "x\xc3", "x\xc0", "x\xe3\x81", "x\xe3", "x\xe0\xa0", "x\xf0\x9f\x98", "x\xf0" };
  for (size_t i = 0; i < sizeof(cut) / sizeof(cut[0]); i++) {
    const char *diags[] = { cut[i] };
    tmt_site_list bad = make_sites(0, 1, diags, 1);
    tmt_scan_summary sum;
    memset(&sum, 0, sizeof(sum));
    tmt_scan_summary_add(&sum, "a.c", &bad, NULL, 0);
    assert(strcmp(sum.diags[0], "x") == 0);
  }
}

static void test_aggregation(void) {
  tmt_scan_summary sum;
  memset(&sum, 0, sizeof(sum));
  const char *arg_a[] = { "-DA" }, *arg_b[] = { "-DB" }, *arg_c[] = { "-DC" };

  tmt_site_list clean = make_sites(3, 0, NULL, 0);
  clean.skipped_out_of_range = 1; clean.skipped_profile = 2; clean.skipped_macro = 3;
  clean.skipped_const_ctx = 4; clean.skipped_unsupported_type = 5;
  tmt_scan_summary_add(&sum, "clean.c", &clean, arg_a, 1);
  assert(sum.files_scanned == 1 && sum.parse_error_files == 0 && sum.parse_errors == 0);
  assert(strcmp(sum.args_file, "clean.c") == 0 && !sum.args_from_error_file);

  /* A second clean file does not replace the shown arguments */
  tmt_scan_summary_add(&sum, "clean2.c", &clean, arg_c, 1);
  assert(strcmp(sum.args_file, "clean.c") == 0 && strcmp(sum.parser_args, "-DA") == 0);

  /* The first file that failed to parse does; an empty diagnostic is not kept */
  const char *d1[] = { "e1", "", "e2", "e3" };
  tmt_site_list bad = make_sites(0, 7, d1, 4);
  bad.skipped_out_of_range = 10;
  tmt_scan_summary_add(&sum, "bad.c", &bad, arg_b, 1);
  assert(strcmp(sum.args_file, "bad.c") == 0 && strcmp(sum.parser_args, "-DB") == 0);
  assert(sum.args_from_error_file);
  assert(sum.diag_count == 3);

  /* Later failing files keep the first one's arguments; diagnostics stop at the cap */
  const char *d2[] = { "e4", "e5", "e6" };
  tmt_site_list bad2 = make_sites(0, 3, d2, 3);
  tmt_scan_summary_add(&sum, "bad2.c", &bad2, arg_c, 1);
  assert(strcmp(sum.args_file, "bad.c") == 0 && strcmp(sum.parser_args, "-DB") == 0);
  assert(sum.diag_count == TMT_SCAN_DIAG_MAX);
  assert(strcmp(sum.diags[0], "e1") == 0 && strcmp(sum.diags[1], "e2") == 0);
  assert(strcmp(sum.diags[2], "e3") == 0 && strcmp(sum.diags[3], "e4") == 0);
  assert(sum.args_from_error_file);

  assert(sum.files_scanned == 4 && sum.parse_error_files == 2 && sum.parse_errors == 10);
  assert(sum.out_of_range == 12 && sum.skipped_profile == 4 && sum.skipped_macro == 6);
  assert(sum.skipped_const_ctx == 8 && sum.skipped_unsupported_type == 10);

  /* Only the first parse_diag_count entries are diagnostics; the rest of the array is not read */
  memset(&sum, 0, sizeof(sum));
  const char *stale[] = { "real", "stale-1", "stale-2", "stale-3" };
  tmt_site_list one = make_sites(0, 1, stale, 4);
  one.parse_diag_count = 1;
  tmt_scan_summary_add(&sum, "one.c", &one, arg_a, 1);
  assert(sum.diag_count == 1 && strcmp(sum.diags[0], "real") == 0);

  /* Exactly the cap in one file is kept whole */
  memset(&sum, 0, sizeof(sum));
  const char *d4[] = { "x1", "x2", "x3", "x4" };
  tmt_site_list four = make_sites(0, 4, d4, 4);
  tmt_scan_summary_add(&sum, "four.c", &four, arg_a, 1);
  assert(sum.diag_count == 4 && strcmp(sum.diags[3], "x4") == 0);
}

static void test_record_round_trip(const char *root) {
  char work[1024];
  make_dir(work, sizeof(work), root, "roundtrip");

  const char *diags[] = { "a.c:1:1: fatal error: 'x.h' file not found", "a.c:2:1: error: second" };
  tmt_site_list bad = make_sites(0, 2, diags, 2);
  bad.skipped_out_of_range = 1; bad.skipped_profile = 2; bad.skipped_macro = 3;
  bad.skipped_const_ctx = 4; bad.skipped_unsupported_type = 5;
  const char *args[] = { "-Iinc", "-DX" };
  assert(tmt_scan_record_write(work, BUILD_A, "/proj/src/a.c", "src/a.c", &bad, args, 2) == 0);

  /* Every diagnostic up to the cap is written, and only those the scan counted */
  char full[1024];
  make_dir(full, sizeof(full), root, "full");
  const char *four_diags[] = { "w1", "w2", "w3", "w4" };
  tmt_site_list four = make_sites(0, 4, four_diags, 4);
  assert(tmt_scan_record_write(full, BUILD_A, "/proj/src/f.c", "src/f.c", &four, args, 2) == 0);
  char *full_body = read_sole_record(full);
  assert(strstr(full_body, "ARGS\t-Iinc -DX\nDIAG\tw1\nDIAG\tw2\nDIAG\tw3\nDIAG\tw4\n"));
  free(full_body);
  char partial[1024];
  make_dir(partial, sizeof(partial), root, "partial");
  four.parse_diag_count = 2;
  assert(tmt_scan_record_write(partial, BUILD_A, "/proj/src/f.c", "src/f.c", &four, args, 2) == 0);
  char *partial_body = read_sole_record(partial);
  assert(count_occurrences(partial_body, "DIAG\t") == 2 && !strstr(partial_body, "w3"));
  free(partial_body);

  char *body = read_sole_record(work);
  assert(strcmp(body,
                "SCAN\t1111222233334444\tsrc/a.c\n"
                "COUNTS\t0\t2\t1\t2\t3\t4\t5\n"
                "ARGS\t-Iinc -DX\n"
                "DIAG\ta.c:1:1: fatal error: 'x.h' file not found\n"
                "DIAG\ta.c:2:1: error: second\n") == 0);
  free(body);

  /* Recompiling the same source with the same arguments replaces its record */
  assert(tmt_scan_record_write(work, BUILD_A, "/proj/src/a.c", "src/a.c", &bad, args, 2) == 0);
  assert(count_records(work) == 1);

  /* The same source compiled with other arguments parses on its own: a clean parse of it must
     not erase the failed one (argument boundaries matter, not just the joined text) */
  char twice[1024];
  make_dir(twice, sizeof(twice), root, "twice");
  tmt_site_list parsed = make_sites(0, 0, NULL, 0);
  const char *other[] = { "-Iinc", "-DY" };
  const char *joined[] = { "-Iinc -DX" };
  assert(tmt_scan_record_write(twice, BUILD_A, "/proj/src/a.c", "src/a.c", &bad, args, 2) == 0);
  assert(tmt_scan_record_write(twice, BUILD_A, "/proj/src/a.c", "src/a.c", &parsed, other, 2) == 0);
  assert(tmt_scan_record_write(twice, BUILD_A, "/proj/src/a.c", "src/a.c", &parsed, joined, 1) == 0);
  assert(tmt_scan_record_write(twice, BUILD_A, "/proj/src/a.c", "src/a.c", &parsed, args, 1) == 0);
  assert(count_records(twice) == 4);
  /* ...and so is the same command run from another directory (a relative -I means another path) */
  char here[4096];
  assert(getcwd(here, sizeof(here)));
  assert(chdir(root) == 0);
  assert(tmt_scan_record_write(twice, BUILD_A, "/proj/src/a.c", "src/a.c", &parsed, args, 2) == 0);
  assert(chdir(here) == 0);
  assert(count_records(twice) == 5);
  assert(tmt_scan_record_write(twice, BUILD_A, "/proj/src/a.c", "src/a.c", &parsed, args, 1) == 0);
  assert(count_records(twice) == 5);
  tmt_scan_summary both;
  memset(&both, 0, sizeof(both));
  tmt_scan_records_load(twice, BUILD_A, &both);
  assert(both.files_scanned == 5 && both.parse_error_files == 1 && both.parse_errors == 2);
  assert(strcmp(both.parser_args, "-Iinc -DX") == 0 && both.args_from_error_file);

  /* Another source and another build add their own records */
  tmt_site_list clean = make_sites(4, 0, NULL, 0);
  clean.skipped_macro = 10;
  assert(tmt_scan_record_write(work, BUILD_A, "/proj/src/b.c", "src/b.c", &clean, args, 1) == 0);
  assert(tmt_scan_record_write(work, BUILD_B, "/proj/src/c.c", "src/c.c", &bad, args, 2) == 0);

  tmt_scan_summary sum;
  memset(&sum, 0, sizeof(sum));
  tmt_scan_records_load(work, BUILD_A, &sum);
  assert(sum.files_scanned == 2 && sum.parse_error_files == 1 && sum.parse_errors == 2);
  assert(sum.out_of_range == 1 && sum.skipped_profile == 2 && sum.skipped_macro == 13);
  assert(sum.skipped_const_ctx == 4 && sum.skipped_unsupported_type == 5);
  assert(sum.diag_count == 2 && strcmp(sum.diags[0], diags[0]) == 0 && strcmp(sum.diags[1], diags[1]) == 0);
  assert(strcmp(sum.args_file, "src/a.c") == 0 && strcmp(sum.parser_args, "-Iinc -DX") == 0);

  memset(&sum, 0, sizeof(sum));
  tmt_scan_records_load(work, BUILD_B, &sum);
  assert(sum.files_scanned == 1 && strcmp(sum.args_file, "src/c.c") == 0);

  /* No scan directory at all leaves the summary untouched */
  memset(&sum, 0, sizeof(sum));
  tmt_scan_records_load(root, BUILD_A, &sum);
  assert(sum.files_scanned == 0);
}

static void test_record_parsing(const char *root) {
  char work[1024], dir[1100];
  make_dir(work, sizeof(work), root, "parsing");
  make_dir(dir, sizeof(dir), work, "scan");

#define REC_HEAD "SCAN\t1111222233334444\t"
  /* Shortest accepted name; no trailing newline; more DIAG lines than are kept */
  /* ...and lines of an unknown kind, and ARGS / DIAG lines that precede the SCAN header */
  write_text(dir, "a.tsv", "ARGS\t-DEARLY\nDIAG\tearly\n"
                           REC_HEAD "ok.c\nCOUNTS\t1\t9\t0\t0\t0\t0\t0\nFUTURE\tfield\nARGS\t-DOK\n"
                           "DIAG\td1\nDIAG\td2\nDIAG\td3\nDIAG\td4\nDIAG\td5");
  write_text(dir, "l.tsv", "ARGS\t-DEARLY\nDIAG\tearly\n" REC_HEAD "early.c\nCOUNTS\t1\t0\t0\t0\t0\t0\t0\n");
  /* Ignored: wrong extension, bare extension, lines before SCAN, missing tab, short COUNTS, no COUNTS */
  write_text(dir, "bb.txt", REC_HEAD "txt.c\nCOUNTS\t1\t1\t0\t0\t0\t0\t0\n");
  write_text(dir, ".tsv", REC_HEAD "hidden.c\nCOUNTS\t1\t1\t0\t0\t0\t0\t0\n");
  write_text(dir, "c.tsv", "COUNTS\t1\t1\t0\t0\t0\t0\t0\nARGS\t-DEARLY\nDIAG\tearly\n");
  write_text(dir, "d.tsv", "SCAN\t1111222233334444\nCOUNTS\t1\t1\t0\t0\t0\t0\t0\n");
  write_text(dir, "e.tsv", REC_HEAD "short.c\nCOUNTS\t1\t1\t0\t0\t0\t0\n");
  write_text(dir, "f.tsv", REC_HEAD "nocounts.c\nARGS\t-DNOCOUNTS\nDIAG\tnocounts\n");
  write_text(dir, "g.tsv", "SCAN\tnothex\tbad.c\nCOUNTS\t1\t1\t0\t0\t0\t0\t0\n");
  write_text(dir, "h.tsv", "");
  /* Not a plain record-sized file: a directory, a symlink, an oversized file */
  char sub[1400];
  make_dir(sub, sizeof(sub), dir, "i.tsv");
  char target[1400], link_path[1400];
  snprintf(target, sizeof(target), "%s/bb.txt", dir);
  snprintf(link_path, sizeof(link_path), "%s/j.tsv", dir);
  assert(symlink(target, link_path) == 0);
  {
    size_t head = strlen(REC_HEAD "big.c\nCOUNTS\t1\t1\t0\t0\t0\t0\t0\nARGS\t");
    size_t big_len = 64 * 1024 + 1;
    char *big = malloc(big_len + 1);
    assert(big);
    memset(big, 'x', big_len);
    memcpy(big, REC_HEAD "big.c\nCOUNTS\t1\t1\t0\t0\t0\t0\t0\nARGS\t", head);
    big[big_len] = '\0';
    write_text(dir, "k.tsv", big);
    /* One byte less is still read */
    big[big_len - 1] = '\0';
    char edge[1024], edge_dir[1100];
    make_dir(edge, sizeof(edge), root, "edge");
    make_dir(edge_dir, sizeof(edge_dir), edge, "scan");
    write_text(edge_dir, "k.tsv", big);
    free(big);
    tmt_scan_summary at_limit;
    memset(&at_limit, 0, sizeof(at_limit));
    tmt_scan_records_load(edge, BUILD_A, &at_limit);
    assert(at_limit.files_scanned == 1 && strcmp(at_limit.args_file, "big.c") == 0);
  }

  tmt_scan_summary sum;
  memset(&sum, 0, sizeof(sum));
  tmt_scan_records_load(work, BUILD_A, &sum);
  assert(sum.files_scanned == 2 && sum.parse_error_files == 1 && sum.parse_errors == 9);
  assert(strcmp(sum.args_file, "ok.c") == 0 && strcmp(sum.parser_args, "-DOK") == 0);
  assert(sum.diag_count == 4 && strcmp(sum.diags[0], "d1") == 0 && strcmp(sum.diags[3], "d4") == 0);
  /* The record whose ARGS / DIAG came before its SCAN line contributes neither */
  tmt_scan_summary early;
  memset(&early, 0, sizeof(early));
  char early_work[1024], early_dir[1100];
  make_dir(early_work, sizeof(early_work), root, "early");
  make_dir(early_dir, sizeof(early_dir), early_work, "scan");
  write_text(early_dir, "l.tsv", "ARGS\t-DEARLY\nDIAG\tearly\n" REC_HEAD "early.c\nCOUNTS\t1\t1\t0\t0\t0\t0\t0\n");
  tmt_scan_records_load(early_work, BUILD_A, &early);
  assert(early.files_scanned == 1 && early.diag_count == 0 && early.parser_args[0] == '\0');

  /* Text read back from the work directory is sanitized again before it can reach a terminal */
  char dirty[1024], dirty_dir[1100];
  make_dir(dirty, sizeof(dirty), root, "dirty");
  make_dir(dirty_dir, sizeof(dirty_dir), dirty, "scan");
  write_text(dirty_dir, "a.tsv", REC_HEAD "a\x1b[31m.c\nCOUNTS\t0\t1\t0\t0\t0\t0\t0\n"
                                 "ARGS\t-DX\x1b]0;title\x07 -DY\nDIAG\tbad\x1b[2Jdiag\n");
  memset(&sum, 0, sizeof(sum));
  tmt_scan_records_load(dirty, BUILD_A, &sum);
  assert(strcmp(sum.args_file, "a.c") == 0);
  assert(strcmp(sum.parser_args, "-DX -DY") == 0);
  assert(strcmp(sum.diags[0], "baddiag") == 0);

  /* Records are read in name order, whatever order the directory returns them in */
  char order[1024], odir[1100];
  make_dir(order, sizeof(order), root, "order");
  make_dir(odir, sizeof(odir), order, "scan");
  for (int i = 39; i >= 0; i--) {
    char name[32], body[256];
    snprintf(name, sizeof(name), "r%02d.tsv", i);
    snprintf(body, sizeof(body), REC_HEAD "f%02d.c\nCOUNTS\t0\t1\t0\t0\t0\t0\t0\nARGS\t-DN=%d\nDIAG\tdiag %02d\n", i, i, i);
    write_text(odir, name, body);
  }
#undef REC_HEAD
  memset(&sum, 0, sizeof(sum));
  tmt_scan_records_load(order, BUILD_A, &sum);
  assert(sum.files_scanned == 40 && sum.parse_error_files == 40);
  assert(strcmp(sum.args_file, "f00.c") == 0 && strcmp(sum.parser_args, "-DN=0") == 0);
  assert(strcmp(sum.diags[0], "diag 00") == 0 && strcmp(sum.diags[1], "diag 01") == 0);
  assert(strcmp(sum.diags[2], "diag 02") == 0 && strcmp(sum.diags[3], "diag 03") == 0);
}

static char *warn_output(const tmt_scan_summary *sum) {
  FILE *fp = tmpfile();
  assert(fp);
  tmt_scan_summary_warn(sum, fp);
  long len = ftell(fp);
  rewind(fp);
  char *out = calloc((size_t)len + 1, 1);
  assert(out);
  assert(fread(out, 1, (size_t)len, fp) == (size_t)len);
  fclose(fp);
  return out;
}

static tmt_scan_summary summary_with_errors(uint32_t parse_errors, uint32_t n_diags, bool args_from_error) {
  tmt_scan_summary sum;
  memset(&sum, 0, sizeof(sum));
  sum.files_scanned = 2;
  sum.parse_error_files = 1;
  sum.parse_errors = parse_errors;
  sum.diag_count = n_diags;
  for (uint32_t i = 0; i < n_diags; i++) snprintf(sum.diags[i], TMT_SCAN_DIAG_LEN, "diag-%u", i);
  sum.args_from_error_file = args_from_error;
  snprintf(sum.args_file, sizeof(sum.args_file), "bad.c");
  snprintf(sum.parser_args, sizeof(sum.parser_args), "-DB");
  return sum;
}

static void test_warning(void) {
  tmt_scan_summary none;
  memset(&none, 0, sizeof(none));
  none.files_scanned = 3;
  char *out = warn_output(&none);
  assert(out[0] == '\0');
  free(out);

  tmt_scan_summary sum = summary_with_errors(2, 2, true);
  out = warn_output(&sum);
  assert(strcmp(out,
                "[tmtc] warning: libclang reported 2 parse error(s) in 1 target file(s) (results may be partial)\n"
                "[tmtc]   diag-0\n"
                "[tmtc]   diag-1\n"
                "[tmtc]   parser arguments for 'bad.c': -DB\n") == 0);
  free(out);

  sum = summary_with_errors(3, 2, false);
  sum.parser_args[0] = '\0';
  out = warn_output(&sum);
  assert(strcmp(out,
                "[tmtc] warning: libclang reported 3 parse error(s) in 1 target file(s) (results may be partial)\n"
                "[tmtc]   diag-0\n"
                "[tmtc]   diag-1\n"
                "[tmtc]   ... 1 more\n") == 0);
  free(out);

  sum = summary_with_errors(1, 1, true);
  sum.parser_args[0] = '\0';
  out = warn_output(&sum);
  assert(strstr(out, "parser arguments for 'bad.c': (none)\n"));
  free(out);
}

static void test_notable(void) {
  tmt_scan_summary sum;
  memset(&sum, 0, sizeof(sum));
  assert(!tmt_scan_summary_notable(&sum, 0));  /* nothing scanned: nothing to explain */
  assert(!tmt_scan_summary_notable(&sum, 5));
  sum.files_scanned = 1;
  assert(tmt_scan_summary_notable(&sum, 0));   /* scanned, zero mutants */
  assert(!tmt_scan_summary_notable(&sum, 1));  /* normal run stays quiet */
  sum.parse_error_files = 1;
  assert(tmt_scan_summary_notable(&sum, 1));   /* parse errors always show */
}

static void test_text(void) {
  tmt_strbuf sb;
  tmt_scan_summary quiet;
  memset(&quiet, 0, sizeof(quiet));
  quiet.files_scanned = 1;
  sb_init(&sb);
  tmt_scan_summary_text(&quiet, 3, &sb);
  assert(sb.len == 0);
  sb_free(&sb);

  /* Clean parse, zero mutants */
  tmt_scan_summary clean;
  memset(&clean, 0, sizeof(clean));
  clean.files_scanned = 2;
  clean.out_of_range = 1; clean.skipped_profile = 2; clean.skipped_macro = 3;
  clean.skipped_const_ctx = 4; clean.skipped_unsupported_type = 5;
  snprintf(clean.args_file, sizeof(clean.args_file), "a.c");
  sb_init(&sb);
  tmt_scan_summary_text(&clean, 0, &sb);
  assert(strcmp(sb.data,
                "scan: 2 file(s) parsed, 0 with libclang parse errors (0 error(s))\n"
                "  no mutants: source parsed cleanly but no mutation rule produced a candidate in scope\n"
                "  candidates not mutated: 1 outside --lines/--since range, 2 need a wider profile (--full), "
                "3 macro-generated, 4 in constant context, 5 unsupported type\n"
                "  parser arguments for 'a.c': (none)\n") == 0);
  sb_free(&sb);

  /* Either filter counter alone brings in the filter line */
  clean.filtered_by_rule = 1;
  sb_init(&sb);
  tmt_scan_summary_text(&clean, 0, &sb);
  assert(strstr(sb.data, "  mutants filtered out: 1 by rule filters, 0 by --candidate/--candidates-from/--shard\n"));
  sb_free(&sb);
  clean.filtered_by_rule = 0;
  clean.filtered_by_selection = 1;
  sb_init(&sb);
  tmt_scan_summary_text(&clean, 0, &sb);
  assert(strstr(sb.data, "  mutants filtered out: 0 by rule filters, 1 by --candidate/--candidates-from/--shard\n"));
  sb_free(&sb);

  /* Parse errors with mutants: diagnostics, no "no mutants" line, no "more" line when all are shown */
  tmt_scan_summary bad = summary_with_errors(2, 2, true);
  sb_init(&sb);
  tmt_scan_summary_text(&bad, 4, &sb);
  assert(count_occurrences(sb.data, "  parse error: ") == 2);
  assert(strstr(sb.data, "  parse error: diag-0\n  parse error: diag-1\n"));
  assert(!strstr(sb.data, "more parse error"));
  assert(!strstr(sb.data, "no mutants"));
  assert(!strstr(sb.data, "filtered out"));
  assert(strstr(sb.data, "  parser arguments for 'bad.c': -DB\n"));
  sb_free(&sb);

  /* Parse errors and zero mutants: says the source did not parse, and how many errors are not shown */
  bad = summary_with_errors(5, 2, true);
  bad.args_file[0] = '\0';
  sb_init(&sb);
  tmt_scan_summary_text(&bad, 0, &sb);
  assert(strstr(sb.data, "scan: 2 file(s) parsed, 1 with libclang parse errors (5 error(s))\n"));
  assert(strstr(sb.data, "  ... 3 more parse error(s)\n"));
  assert(strstr(sb.data, "  no mutants: target source could not be fully parsed"));
  assert(!strstr(sb.data, "parser arguments"));
  sb_free(&sb);
}

static void test_json(void) {
  tmt_scan_summary sum = summary_with_errors(4, 3, true);
  sum.out_of_range = 1; sum.skipped_profile = 2; sum.skipped_macro = 3;
  sum.skipped_const_ctx = 4; sum.skipped_unsupported_type = 5;
  sum.filtered_by_rule = 6; sum.filtered_by_selection = 7;
  snprintf(sum.diags[1], TMT_SCAN_DIAG_LEN, "has \"quotes\"");
  tmt_strbuf sb;
  sb_init(&sb);
  tmt_scan_summary_json(&sum, &sb);
  assert(strcmp(sb.data,
                "{\"files_scanned\":2,\"parse_error_files\":1,\"parse_errors\":4,"
                "\"out_of_range\":1,\"needs_wider_profile\":2,\"macro_generated\":3,"
                "\"constant_context\":4,\"unsupported_type\":5,"
                "\"filtered_by_rule\":6,\"filtered_by_selection\":7,"
                "\"diagnostics\":[\"diag-0\",\"has \\\"quotes\\\"\",\"diag-2\"],"
                "\"parser_args_file\":\"bad.c\",\"parser_args\":\"-DB\"}") == 0);
  sb_free(&sb);

  tmt_scan_summary empty;
  memset(&empty, 0, sizeof(empty));
  sb_init(&sb);
  tmt_scan_summary_json(&empty, &sb);
  assert(strstr(sb.data, "\"diagnostics\":[],\"parser_args_file\":\"\",\"parser_args\":\"\"}"));
  sb_free(&sb);
}

/* JSON strings are always UTF-8: whole characters pass, anything else becomes U+FFFD */
static void test_json_utf8(void) {
  static const struct { const char *in, *out; } cases[] = {
    {"plain", "\"plain\""},
    {"\xe3\x81\x82\xe3\x81\x84", "\"\xe3\x81\x82\xe3\x81\x84\""},           /* whole characters */
    {"\x81\x82\xe3\x81\x84", "\"\\ufffd\\ufffd\xe3\x81\x84\""},             /* a tail cut from the start */
    {"ab\xe3\x81", "\"ab\\ufffd\\ufffd\""},                                    /* cut at the end */
    {"\xc0\xaf", "\"\\ufffd\\ufffd\""},                                        /* overlong */
    {"\xed\xa0\x80", "\"\\ufffd\\ufffd\\ufffd\""},                            /* surrogate */
    {"\xf4\x90\x80\x80", "\"\\ufffd\\ufffd\\ufffd\\ufffd\""},                /* beyond U+10FFFF */
    {"\xf0\x9f\x98\x80!", "\"\xf0\x9f\x98\x80!\""},                          /* 4 bytes */
    {"\xc2\xa9\x7f", "\"\xc2\xa9\x7f\""},
    {"\xe0\xa0\x80\xef\xbf\xbf", "\"\xe0\xa0\x80\xef\xbf\xbf\""},          /* the 3-byte bounds */
    {"\xe0\x9f\xbf", "\"\\ufffd\\ufffd\\ufffd\""},
    {"\xf0\x90\x80\x80\xf4\x8f\xbf\xbf", "\"\xf0\x90\x80\x80\xf4\x8f\xbf\xbf\""},
    {"\xf0\x8f\xbf\xbf", "\"\\ufffd\\ufffd\\ufffd\\ufffd\""},
    {"\xc1\xbf\xc2\x80", "\"\\ufffd\\ufffd\xc2\x80\""},
    {"\xf5\x80", "\"\\ufffd\\ufffd\""},
    {"\xed\x9f\xbf\xee\x80\x80", "\"\xed\x9f\xbf\xee\x80\x80\""},            /* around the surrogates */
  };
  for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
    tmt_strbuf sb;
    sb_init(&sb);
    sb_append_json_escaped(&sb, cases[i].in);
    if (strcmp(sb.data, cases[i].out) != 0) {
      fprintf(stderr, "json utf8 case %zu: got %s\n", i, sb.data);
      assert(0);
    }
    sb_free(&sb);
  }
}

/* Terminal text keeps whole characters only */
static void test_terminal_utf8(void) {
  char out[16];
  tmt_sanitize_terminal("\x81\x82\xe3\x81\x84x", out, sizeof(out));
  assert(strcmp(out, "??\xe3\x81\x84x") == 0);
  tmt_sanitize_terminal("ab\xe3\x81", out, sizeof(out)); /* cut at the end: dropped */
  assert(strcmp(out, "ab") == 0);
  tmt_sanitize_terminal("ab\xe3\x81z", out, sizeof(out)); /* cut in the middle */
  assert(strcmp(out, "ab??z") == 0);
  tmt_sanitize_terminal("\xc2\x9b[31m\xc2\xa9", out, sizeof(out));
  assert(strcmp(out, "[31m\xc2\xa9") == 0);
  char small[6];
  tmt_sanitize_terminal("abc\xe3\x81\x82\xe3\x81\x84", small, sizeof(small)); /* 5 bytes fit: not a cut character */
  assert(strcmp(small, "abc") == 0);
  tmt_sanitize_terminal("ab\xe3\x81\x82", small, sizeof(small));
  assert(strcmp(small, "ab\xe3\x81\x82") == 0);
}

/* The regions OpenMP hides are a note among the diagnostics, not a parse error */
static void test_openmp_note(void) {
  static const char advice[] = "[tmtc]   libclang does not show the code in these regions, so none of it is mutated. "
                               "To mutate it, run again with --source-only --parse-arg -fno-openmp\n";
  const char *arg[] = { "-fopenmp" };
  const char *first[] = { "OpenMP: 2 region(s) not scanned in 1 file(s) (first: a.c:5)" };
  const char *second[] = { "OpenMP: 3 region(s) not scanned in 1 file(s) (first: b.c:9)" };
  tmt_site_list a = make_sites(0, 0, first, 1), b = make_sites(0, 0, second, 1);
  char expected[1024];

  /* One note for all files, with the first place */
  tmt_scan_summary sum;
  memset(&sum, 0, sizeof(sum));
  tmt_scan_summary_add(&sum, "a.c", &a, arg, 1);
  tmt_scan_summary_add(&sum, "b.c", &b, arg, 1);
  assert(sum.diag_count == 1 && sum.parse_errors == 0 && sum.parse_error_files == 0);
  assert(strcmp(sum.diags[0], "OpenMP: 5 region(s) not scanned in 2 file(s) (first: a.c:5)") == 0);
  assert(tmt_scan_summary_notable(&sum, 7));
  char *out = warn_output(&sum);
  snprintf(expected, sizeof(expected), "[tmtc] warning: %s\n%s", sum.diags[0], advice);
  assert(strcmp(out, expected) == 0);
  free(out);

  tmt_strbuf sb;
  sb_init(&sb);
  tmt_scan_summary_text(&sum, 0, &sb);
  assert(strstr(sb.data, "  not mutated: OpenMP: 5 region(s) not scanned in 2 file(s) (first: a.c:5)\n"));
  assert(strstr(sb.data, "  no mutants: OpenMP regions were not scanned"));
  assert(!strstr(sb.data, "parsed cleanly") && !strstr(sb.data, "parse error: ") && !strstr(sb.data, " more "));
  sb_free(&sb);
  sb_init(&sb);
  tmt_scan_summary_json(&sum, &sb);
  assert(strstr(sb.data, ",\"openmp_regions_not_scanned\":5"));
  sb_free(&sb);

  /* Among parse errors that fill the list it takes the last place, and the errors left out are counted */
  const char *errors[] = { "e1", "e2", "e3", "e4" };
  tmt_site_list bad = make_sites(0, 4, errors, 4);
  memset(&sum, 0, sizeof(sum));
  tmt_scan_summary_add(&sum, "bad.c", &bad, arg, 1);
  tmt_scan_summary_add(&sum, "a.c", &a, arg, 1);
  assert(sum.diag_count == TMT_SCAN_DIAG_MAX && strcmp(sum.diags[2], "e3") == 0);
  assert(strcmp(sum.diags[3], first[0]) == 0);
  out = warn_output(&sum);
  snprintf(expected, sizeof(expected),
           "[tmtc] warning: %s\n%s"
           "[tmtc] warning: libclang reported 4 parse error(s) in 1 target file(s) (results may be partial)\n"
           "[tmtc]   e1\n[tmtc]   e2\n[tmtc]   e3\n[tmtc]   ... 1 more\n"
           "[tmtc]   parser arguments for 'bad.c': -fopenmp\n", first[0], advice);
  assert(strcmp(out, expected) == 0);
  free(out);
  sb_init(&sb);
  tmt_scan_summary_text(&sum, 1, &sb);
  assert(count_occurrences(sb.data, "  parse error: ") == 3 && strstr(sb.data, "  ... 1 more parse error(s)\n"));
  sb_free(&sb);

  /* An error that only looks alike is an error, and no note means no field */
  const char *alike[] = { "a.c:1:1: error: OpenMP: 2 region(s) not scanned in 1 file(s) (first: a.c:5)" };
  tmt_site_list err = make_sites(0, 1, alike, 1);
  memset(&sum, 0, sizeof(sum));
  tmt_scan_summary_add(&sum, "a.c", &err, arg, 1);
  sb_init(&sb);
  tmt_scan_summary_json(&sum, &sb);
  assert(!strstr(sb.data, "openmp_regions_not_scanned"));
  sb_free(&sb);
}

int main(int argc, char **argv) {
  assert(argc == 2);
  test_parse_arg_resolution();
  test_glob();
  test_clone_excludes();
  test_json_utf8();
  test_terminal_utf8();
  test_ignore_directives();
  test_expr_mentions_bound();
  test_expr_mentions_limit();
  test_ignore_map();
  test_cc_flags();
  test_argument_joining();
  test_aggregation();
  test_utf8_truncation();
  char root[4096];
  assert(realpath(argv[1], root));
  test_record_round_trip(root);
  test_record_parsing(root);
  test_warning();
  test_notable();
  test_text();
  test_json();
  test_openmp_note();
  printf("test_scan_diag: ALL PASSED\n");
  return 0;
}
