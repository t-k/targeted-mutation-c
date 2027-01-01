/* Link manifests written by tmt-cc: the SITE2 records of 0.4.0 carry the rules a tmt:ignore
   covers, and SITE records from an older tmt-cc (a persistent --work-dir) still load.
   Includes campaign.c to reach its static reader. */
/* Inject a single allocation failure in the campaign, never in the compiler or the runner. */
#define _POSIX_C_SOURCE 200809L
#define _XOPEN_SOURCE 700
#ifdef __APPLE__
#define _DARWIN_C_SOURCE
#else
#ifndef _DEFAULT_SOURCE
#define _DEFAULT_SOURCE
#endif
#endif
#include <stdlib.h>
#include "../src/c/tmt_internal.h"
static bool fail_source_marker, fail_project_entry;
#define sb_appendf(buf, fmt, ...) ((fail_project_entry && !strcmp(__func__, "compute_project_content_digest")) \
                                  ? (fail_project_entry = false, -1) : sb_appendf(buf, fmt, __VA_ARGS__))
#define sb_append_str(buf, str) ((fail_source_marker && !strcmp((str), "|SO1")) \
                                 ? (fail_source_marker = false, -1) : sb_append_str(buf, str))
static const char *fail_calloc_in;
static size_t fail_width;
#define calloc(n, width) ((fail_calloc_in && !strcmp(__func__, fail_calloc_in) && (width) == fail_width) \
                          ? (fail_calloc_in = NULL, (void *)NULL) : calloc(n, width))
#define getloadavg(values, count) (*(values) = 1e9, 1)
#include "../src/c/campaign.c"
#undef getloadavg
#undef calloc
#undef sb_append_str
#undef sb_appendf

#include <assert.h>
#include <signal.h>

#define FIELDS "1\t1\t3\t1\t10\t15\t12\t13\t10\t11\t14\t15\t2\t10\t1\t1\t1\t0\t0000000000000005\tf.c\tf\ta < 5"

static void write_manifest(const char *dir, const char *body) {
  char mdir[640], path[700];
  snprintf(mdir, sizeof(mdir), "%s/manifests", dir);
  mkdir(mdir, 0700);
  snprintf(path, sizeof(path), "%s/m.tsv", mdir);
  FILE *f = fopen(path, "w");
  assert(f);
  fprintf(f, "MANIFEST\t00000000000000ab\n%s", body);
  fclose(f);
}

static void expect_site(const char *dir, const char *site_line, uint8_t ignored, const char *spec,
                        const char *reason) {
  char body[1024];
  snprintf(body, sizeof(body), "%s\n", site_line);
  write_manifest(dir, body);
  tmt_site_list sites = {0};
  uint64_t bid = 0;
  bool mismatch = false;
  int count = 0;
  assert(load_manifests(dir, 0xabULL, &bid, &sites, &mismatch, &count) == 0);
  if (sites.count != 1 || sites.items[0].ignored != ignored || strcmp(sites.items[0].ignore_spec, spec) != 0 ||
      strcmp(sites.items[0].ignore_reason, reason) != 0) {
    fprintf(stderr, "'%s': count %zu ignored %u/%u spec '%s'/'%s' reason '%s'/'%s'\n", site_line, sites.count,
            sites.count ? sites.items[0].ignored : 0, ignored, sites.count ? sites.items[0].ignore_spec : "", spec,
            sites.count ? sites.items[0].ignore_reason : "", reason);
    assert(0);
  }
  assert(sites.items[0].line == 2 && sites.items[0].col == 10 && strcmp(sites.items[0].expr_text, "a < 5") == 0);
  tmt_site_list_free(&sites);
}

static long file_size(const char *p) {
  struct stat st;
  return stat(p, &st) == 0 ? (long)st.st_size : -1;
}

/* A source mutant on an expression with a line comment and a line break in it: only the part
   that differs is written, the comment and the break stay */
static void apply_one(const char *src, const char *expr_in_src, const char *original, const char *replacement,
                      const char *want) {
  tmt_mutant m;
  memset(&m, 0, sizeof(m));
  const char *at = strstr(src, expr_in_src);
  assert(at);
  m.start_off = (uint32_t)(at - src);
  m.end_off = m.start_off + (uint32_t)strlen(expr_in_src);
  snprintf(m.original, sizeof(m.original), "%s", original);
  snprintf(m.replacement, sizeof(m.replacement), "%s", replacement);
  char *out = NULL;
  size_t out_len = 0;
  assert(tmt_apply_single_source_mutant(src, strlen(src), &m, &out, &out_len) == 0);
  if (strcmp(out, want) != 0) fprintf(stderr, "got:\n%s\nwant:\n%s\n", out, want);
  assert(strcmp(out, want) == 0 && out_len == strlen(want));
  free(out);
}

/* A rewrite that cannot be told right is refused (the mutant is not rebuilt) */
static void apply_refused(const char *src, const char *expr_in_src, const char *original, const char *replacement) {
  tmt_mutant m;
  memset(&m, 0, sizeof(m));
  const char *at = strstr(src, expr_in_src);
  assert(at);
  m.start_off = (uint32_t)(at - src);
  m.end_off = m.start_off + (uint32_t)strlen(expr_in_src);
  snprintf(m.original, sizeof(m.original), "%s", original);
  snprintf(m.replacement, sizeof(m.replacement), "%s", replacement);
  char *out = NULL;
  size_t out_len = 0;
  int rc = tmt_apply_single_source_mutant(src, strlen(src), &m, &out, &out_len);
  if (rc == 0) fprintf(stderr, "unexpected rewrite:\n%s\n", out);
  assert(rc != 0);
}

/* A margin's own form names the type of its operands by a macro (C and C++ write it differently), defined at the
   start of the file: behind a byte order mark, and with the lines after it numbered as before */
static void test_margin_type_definition(void) {
  static const char bom[] = "\xef\xbb\xbf", body[] = "int f(int a, int b) { return a < b; }\nint g(void) { return __LINE__; }\n";
  for (int marked = 0; marked < 2; marked++) {
    for (int replay = 0; replay < 2; replay++) {
      char src[200], want[200];
      snprintf(src, sizeof(src), "%s%s", marked ? bom : "", body);
      tmt_mutant m;
      memset(&m, 0, sizeof(m));
      m.rule = TMT_RULE_CMP_MARGIN;
      m.dom = TMT_DOM_I32;
      m.orig_op = TMT_OP_LT;
      m.mut_op_or_mode = 2;
      m.uses_source_replay = (uint8_t)replay;
      snprintf(m.original, sizeof(m.original), "a < b");
      snprintf(m.replacement, sizeof(m.replacement), "a < ((int)(b) + 1)");
      m.start_off = (uint32_t)(strstr(src, "a < b") - src);
      m.end_off = m.start_off + 5;
      char form[256];
      assert(tmt_margin_source_form(&m, form, sizeof(form)) == 0);
      /* the names of the types stand in the definition alone */
      assert(strstr(form, "__auto_type") == NULL && (strstr(form, "TMT_SOURCE_AUTO") != NULL) == (replay == 1));
      memcpy(m.replacement, form, sizeof(form));
      char *out = NULL;
      size_t len = 0;
      assert(tmt_apply_single_source_mutant(src, strlen(src), &m, &out, &len) == 0 && len == strlen(out));
      assert((strncmp(out, bom, 3) == 0) == (marked == 1));
      const char *text = out + (marked ? 3 : 0);
      const char *line = strstr(text, "#line 1\n");
      assert((line != NULL) == (replay == 1) && (strncmp(text, "#if defined(__cplusplus)", 24) == 0) == (replay == 1));
      if (line) text = line + 8;
      snprintf(want, sizeof(want), "int f(int a, int b) { return ");
      assert(strncmp(text, want, strlen(want)) == 0 && strcmp(strchr(text, '\n'), strchr(body, '\n')) == 0);
      free(out);
    }
  }
}

static void test_multiline_source_mutant(void) {
  static const char src[] = "int f(int x) {\n  return x < // why\n         10;\n}\n";
  static const char expr[] = "x < // why\n         10";
  static const char recorded[] = "x < // why          10"; /* as the scan record carries it */
  apply_one(src, expr, recorded, "x <= // why          10", "int f(int x) {\n  return x <= // why\n         10;\n}\n");
  apply_one(src, expr, recorded, "x >= // why          10", "int f(int x) {\n  return x >= // why\n         10;\n}\n");
  /* (the line break of the part it drops comes after it: the lines below keep their numbers) */
  apply_one(src, expr, recorded, "x < 9", "int f(int x) {\n  return x < 9\n;\n}\n");
  /* The text as a direct scan records it (with the line break) */
  apply_one(src, expr, expr, "x <= // why\n         10", "int f(int x) {\n  return x <= // why\n         10;\n}\n");
  /* A span that is not the recorded expression (the record lost a character the source has, such as
     a bidirectional control in a string): refused, a rewrite from the record would change it too */
  apply_refused(src, expr, "y < 10", "y <= 10");
  /* Of the same length but another text: refused too */
  apply_refused(src, expr, "y < // why          10", "y <= // why          10");
  /* A line break before the change and none after it */
  static const char src2[] = "int g(int a) { return a\n    < 10; }\n";
  apply_one(src2, "a\n    < 10", "a     < 10", "a     <= 10", "int g(int a) { return a\n    <= 10; }\n");
  /* Replaced whole across a line break: the break comes after it, so __LINE__ below stays */
  static const char src4[] = "int h(int x, int n) {\n  int c = x < (n +\n 0);\n  return c + (__LINE__ == 4);\n}\n";
  apply_one(src4, "x < (n +\n 0)", "x < (n +  0)", "M(x, n)",
            "int h(int x, int n) {\n  int c = M(x, n\n);\n  return c + (__LINE__ == 4);\n}\n");
  /* An operand with a line comment moved into a wrapper: the comment becomes a block comment, so it
     does not run over the code after it */
  static const char src5[] = "int g(int a, int b, int c) {\n  return (a // why\n + b) && c;\n}\n";
  apply_one(src5, "(a // why\n + b) && c", "(a // why  + b) && c", "!!((a // why  + b))",
            "int g(int a, int b, int c) {\n  return !!((a /* why*/  + b))\n;\n}\n");
  /* Two comments, each converted where it is */
  static const char src6[] = "int g(int a, int b) {\n  return (a // one\n + b // two\n) && 1;\n}\n";
  apply_one(src6, "(a // one\n + b // two\n) && 1", "(a // one  + b // two ) && 1", "!!((a // one  + b // two ))",
            "int g(int a, int b) {\n  return !!((a /* one*/  + b /* two*/ ))\n\n;\n}\n");
  /* A comment holding the end of a block comment: that end is broken up inside the block comment */
  static const char src7[] = "int g(int a, int b) {\n  return (a // x*/y\n + b) && 1;\n}\n";
  apply_one(src7, "(a // x*/y\n + b) && 1", "(a // x*/y  + b) && 1", "!!((a // x*/y  + b))",
            "int g(int a, int b) {\n  return !!((a /* x* /y*/  + b))\n;\n}\n");
  /* The comment's text in a string literal the mutant keeps is left as it is */
  static const char src9[] = "int g(int a, int b, const char *s) {\n  return (a // why\n + b) && (s[1] == \"// why\"[1]);\n}\n";
  apply_one(src9, "(a // why\n + b) && (s[1] == \"// why\"[1])", "(a // why  + b) && (s[1] == \"// why\"[1])",
            "(!!((s[1] == \"// why\"[1])))",
            "int g(int a, int b, const char *s) {\n  return (!!((s[1] == \"// why\"[1]))\n);\n}\n");
  /* CRLF line endings: the comment ends before the carriage return */
  static const char src10[] = "int g(int a, int b) {\r\n  return (a // why\r\n + b) && 1;\r\n}\r\n";
  apply_one(src10, "(a // why\r\n + b) && 1", "(a // why   + b) && 1", "!!((a // why   + b))",
            "int g(int a, int b) {\r\n  return !!((a /* why*/   + b))\n;\r\n}\r\n");
  /* "//" in a string literal or in a block comment is not a line comment */
  static const char src8[] = "int g(const char *s, int b) {\n  return (s[0] == \"//\"[0] /* a // b */\n + b) && 1;\n}\n";
  apply_one(src8, "(s[0] == \"//\"[0] /* a // b */\n + b) && 1", "(s[0] == \"//\"[0] /* a // b */  + b) && 1",
            "!!((s[0] == \"//\"[0] /* a // b */  + b))",
            "int g(const char *s, int b) {\n  return !!((s[0] == \"//\"[0] /* a // b */  + b))\n;\n}\n");
  /* A tab in a character literal of the written part: the literal's bytes come back */
  static const char src11[] = "int g(int x, int n) {\n  return x < n + '\t';\n}\n";
  apply_one(src11, "x < n + '\t'", "x < n + ' '", "x < ((int)(n + ' ') + 1)",
            "int g(int x, int n) {\n  return x < ((int)(n + '\t') + 1);\n}\n");
  /* A literal of the same length but another text is not given those bytes */
  apply_one(src11, "x < n + '\t'", "x < n + ' '", "x < ((int)(n + 'a') + 1)",
            "int g(int x, int n) {\n  return x < ((int)(n + 'a') + 1);\n}\n");
  /* A tab in a line comment: found all the same */
  static const char src12[] = "int g(int a, int b, int c) {\n  return (a // why\tbecause\n + b) && c;\n}\n";
  apply_one(src12, "(a // why\tbecause\n + b) && c", "(a // why because  + b) && c", "!!((a // why because  + b))",
            "int g(int a, int b, int c) {\n  return !!((a /* why because*/  + b))\n;\n}\n");
  /* Two comments, one the start of the other ("// a" and "// a +n"): which is which cannot be told */
  static const char src13[] = "int g(int n, int flag) {\n  return (1 // a\n+n // a +n\n) && flag;\n}\n";
  apply_refused(src13, "(1 // a\n+n // a +n\n) && flag", "(1 // a +n // a +n ) && flag", "!!((1 // a +n // a +n ))");
  /* A space and a tab character literal read the same flattened: refused */
  static const char src14[] = "int g(int x, int f) {\n  return x < (f ? ' ' : '\t');\n}\n";
  apply_refused(src14, "x < (f ? ' ' : '\t')", "x < (f ? ' ' : ' ')", "x < ((int)((f ? ' ' : ' ')) + 1)");
  /* A __LINE__ written on the first line of a span over two lines would read another line */
  static const char src15[] = "int g(void) {\n  return 1 &&\n    (__LINE__ == 3);\n}\n";
  apply_refused(src15, "1 &&\n    (__LINE__ == 3)", "1 &&     (__LINE__ == 3)", "!!((__LINE__ == 3))");
  /* One the rewrite leaves in place (the replacement's tail) stays on its line */
  apply_one(src15, "1 &&\n    (__LINE__ == 3)", "1 &&     (__LINE__ == 3)", "(__LINE__ == 3)",
            "int g(void) {\n  return \n(__LINE__ == 3);\n}\n");
  /* A line comment carried onto the next line by a backslash: what follows is comment, refused */
  static const char src16[] = "int g(int a, int b, int c) {\n  return (a // note \\\n+ 1\n+ b) && c;\n}\n";
  apply_refused(src16, "(a // note \\\n+ 1\n+ b) && c", "(a // note \\ + 1 + b) && c", "!!((a // note \\ + 1 + b))");
  /* The backslash followed by spaces still continues the comment (compilers allow it): refused */
  static const char src17[] = "int g(int a, int b, int c) {\n  return (a // note \\  \n+ 1\n+ b) && c;\n}\n";
  apply_refused(src17, "(a // note \\  \n+ 1\n+ b) && c", "(a // note \\   + 1 + b) && c", "!!((a // note \\   + 1 + b))");
  /* A string spliced over two lines: its line break would be counted twice, refused */
  static const char src18[] = "int g(const char *s, int c) {\n  return (s == \"a\\\nb\") && c;\n}\n";
  apply_refused(src18, "(s == \"a\\\nb\") && c", "(s == \"a\\ b\") && c", "!!((s == \"a\\ b\"))");
  /* The same spliced after CR LF: the literal is read to its end, and refused */
  static const char src20[] = "int g(const char *s, int c) {\r\n  return (s == \"a\\\r\nb\") && c;\r\n}\r\n";
  apply_refused(src20, "(s == \"a\\\r\nb\") && c", "(s == \"a\\  b\") && c", "!!((s == \"a\\  b\"))");
  /* Two backslashes, then a line break: the second splices, the first escapes what follows ("a\\n"
     is a newline): the literal is read to its end and refused, after LF and after CR LF */
  static const char src21[] = "int g(const char *s, int c) {\n  return (s[1] == \"a\\\\\nn\"[1]) && c;\n}\n";
  apply_refused(src21, "(s[1] == \"a\\\\\nn\"[1]) && c", "(s[1] == \"a\\\\ n\"[1]) && c", "!!((s[1] == \"a\\\\ n\"[1]))");
  static const char src22[] = "int g(const char *s, int c) {\r\n  return (s[1] == \"a\\\\\r\nn\"[1]) && c;\r\n}\r\n";
  apply_refused(src22, "(s[1] == \"a\\\\\r\nn\"[1]) && c", "(s[1] == \"a\\\\  n\"[1]) && c", "!!((s[1] == \"a\\\\  n\"[1]))");
  /* Spaces between the splicing backslash and the line break (compilers allow them): still a splice */
  static const char src23[] = "int g(const char *s, int c) {\n  return (s[1] == \"a\\\\  \nn\"[1]) && c;\n}\n";
  apply_refused(src23, "(s[1] == \"a\\\\  \nn\"[1]) && c", "(s[1] == \"a\\\\   n\"[1]) && c", "!!((s[1] == \"a\\\\   n\"[1]))");
  /* A C23 digit separator is no quote: the comment after it is found */
  static const char src24[] = "int g(int n, int extra, int flag) {\n  return (n < 1'000 // guard\n+ extra) && flag;\n}\n";
  apply_one(src24, "(n < 1'000 // guard\n+ extra) && flag", "(n < 1'000 // guard + extra) && flag", "!!((n < 1'000 // guard + extra))",
            "int g(int n, int extra, int flag) {\n  return !!((n < 1'000 /* guard*/ + extra))\n;\n}\n");
  /* A line comment that mentions the block opener: split, so -Wcomment has nothing to say */
  static const char src19[] = "int g(int a, int b, int c) {\n  return (a // see /* here\n + b) && c;\n}\n";
  apply_one(src19, "(a // see /* here\n + b) && c", "(a // see /* here  + b) && c", "!!((a // see /* here  + b))",
            "int g(int a, int b, int c) {\n  return !!((a /* see / * here*/  + b))\n;\n}\n");
  /* A record that fills its buffer may be cut off: the rewrite is refused even when the cut-off text
     would compile (a replacement of 255 bytes, an original of 255 bytes) */
  {
    static char long_src[600];
    char expr[300];
    memset(expr, ' ', 254);
    expr[0] = 'a';
    memcpy(expr + 245, "&& b || c", 9);
    expr[254] = '\0';
    snprintf(long_src, sizeof(long_src), "int f(int a, int b, int c) {\n  return %s;\n}\n", expr);
    char repl[300];
    snprintf(repl, sizeof(repl), "(%s)", expr); /* 256 bytes: cut to 255 in the record */
    apply_refused(long_src, expr, expr, repl);
    char shorter[300];
    snprintf(shorter, sizeof(shorter), "%.253s", expr);
    snprintf(repl, sizeof(repl), "(%s)", shorter); /* 255 bytes: fills the record */
    apply_refused(long_src, expr, expr, repl);
  }
  /* A letter next to the written part is kept apart from it: return(a) < b */
  static const char src25[] = "int f(int a, int b) {\n  return(a) < b;\n}\n";
  apply_one(src25, "(a) < b", "(a) < b", "__extension__ ((a) <= b)",
            "int f(int a, int b) {\n  return __extension__ ((a) <= b);\n}\n");
  /* Inside the expression the neighbour is part of it: 18 as 17 writes 7 after the 1 */
  static const char src27[] = "int f(int age) {\n  return age >= 18;\n}\n";
  apply_one(src27, "age >= 18", "age >= 18", "age >= 17", "int f(int age) {\n  return age >= 17;\n}\n");
  /* A line splice outside literals in a flattened record is put back from the source */
  static const char src26[] = "int f(int a, int b) {\n  return a && \\\n         b;\n}\n";
  apply_one(src26, "a && \\\n         b", "a && \\          b", "(a || \\          b)",
            "int f(int a, int b) {\n  return (a || \\\n         b);\n}\n");
  /* An expression that ends the buffer */
  static const char src3[] = "a\n< 10";
  apply_one(src3, "a\n< 10", "a < 10", "a <= 10", "a\n<= 10");
}

/* The overflow-free source of a comparison-margin mutant, for the sanitizer build */
static void margin_case(uint32_t dom, uint32_t op, uint32_t mode, const char *original, const char *replacement,
                        const char *want) {
  tmt_mutant m;
  memset(&m, 0, sizeof(m));
  m.rule = TMT_RULE_CMP_MARGIN;
  m.dom = dom;
  m.orig_op = op;
  m.mut_op_or_mode = mode;
  snprintf(m.original, sizeof(m.original), "%s", original);
  snprintf(m.replacement, sizeof(m.replacement), "%s", replacement);
  char out[256];
  int rc = tmt_margin_source_form(&m, out, sizeof(out));
  if (want == NULL) {
    if (rc == 0) fprintf(stderr, "margin '%s': unexpected form %s\n", replacement, out);
    assert(rc != 0);
    return;
  }
  if (rc != 0 || strcmp(out, want) != 0) fprintf(stderr, "margin '%s':\n got %s\nwant %s\n", replacement, rc ? "-" : out, want);
  assert(rc == 0 && strcmp(out, want) == 0);
}

static void test_margin_source_form(void) {
  margin_case(TMT_DOM_U64, TMT_OP_LT, 2, "lo < hi", "lo < ((unsigned long long)(hi) + 1ULL)",
              "__extension__ ({ unsigned long long __tmt_margin_l = (lo), __tmt_margin_r = (hi); __tmt_margin_r == ~0ULL ? __tmt_margin_l < __tmt_margin_r : "
              "__tmt_margin_l < (unsigned long long)(__tmt_margin_r + 1ULL); })");
  margin_case(TMT_DOM_I32, TMT_OP_GE, 1, "a->n >= b + c", "a->n >= ((int)(b + c) - 1)",
              "__extension__ ({ int __tmt_margin_l = (a->n), __tmt_margin_r = (b + c); __tmt_margin_r == (-__INT_MAX__ - 1) ? __tmt_margin_l >= __tmt_margin_r : "
              "__tmt_margin_l >= (int)(__tmt_margin_r - 1); })");
  margin_case(TMT_DOM_U32, TMT_OP_LE, 1, "x<=y", "x<= ((unsigned int)(y) - 1U)",
              "__extension__ ({ unsigned int __tmt_margin_l = (x), __tmt_margin_r = (y); __tmt_margin_r == 0U ? __tmt_margin_l <= __tmt_margin_r : "
              "__tmt_margin_l <= (unsigned int)(__tmt_margin_r - 1U); })");
  /* Each type at both ends */
  margin_case(TMT_DOM_I32, TMT_OP_LT, 2, "i < n", "i < ((int)(n) + 1)",
              "__extension__ ({ int __tmt_margin_l = (i), __tmt_margin_r = (n); __tmt_margin_r == __INT_MAX__ ? __tmt_margin_l < __tmt_margin_r : "
              "__tmt_margin_l < (int)(__tmt_margin_r + 1); })");
  margin_case(TMT_DOM_U32, TMT_OP_LT, 2, "i < n", "i < ((unsigned int)(n) + 1U)",
              "__extension__ ({ unsigned int __tmt_margin_l = (i), __tmt_margin_r = (n); __tmt_margin_r == ~0U ? __tmt_margin_l < __tmt_margin_r : "
              "__tmt_margin_l < (unsigned int)(__tmt_margin_r + 1U); })");
  margin_case(TMT_DOM_I64, TMT_OP_LT, 1, "i < n", "i < ((long long)(n) - 1LL)",
              "__extension__ ({ long long __tmt_margin_l = (i), __tmt_margin_r = (n); __tmt_margin_r == (-__LONG_LONG_MAX__ - 1LL) ? __tmt_margin_l < __tmt_margin_r : "
              "__tmt_margin_l < (long long)(__tmt_margin_r - 1LL); })");
  margin_case(TMT_DOM_U64, TMT_OP_LT, 1, "i < n", "i < ((unsigned long long)(n) - 1ULL)",
              "__extension__ ({ unsigned long long __tmt_margin_l = (i), __tmt_margin_r = (n); __tmt_margin_r == 0ULL ? __tmt_margin_l < __tmt_margin_r : "
              "__tmt_margin_l < (unsigned long long)(__tmt_margin_r - 1ULL); })");
  /* A domain or an operator outside the comparisons the probe takes */
  margin_case(TMT_DOM_I32 - 1, TMT_OP_LT, 2, "i < n", "i < ((unsigned long long)(n) + 1ULL)", NULL);
  margin_case(TMT_DOM_U64 + 1, TMT_OP_LT, 2, "i < n", "i < ((unsigned long long)(n) + 1ULL)", NULL);
  margin_case(TMT_DOM_I32, TMT_OP_LT - 1, 2, "i >= n", "i >= ((int)(n) + 1)", NULL);
  margin_case(TMT_DOM_I32, TMT_OP_GE + 1, 2, "i >= n", "i >= ((int)(n) + 1)", NULL);
  margin_case(TMT_DOM_I64, TMT_OP_GT, 2, "(a > b) > c", "(a > b) > ((long long)(c) + 1LL)",
              "__extension__ ({ long long __tmt_margin_l = ((a > b)), __tmt_margin_r = (c); __tmt_margin_r == __LONG_LONG_MAX__ ? __tmt_margin_l > __tmt_margin_r : "
              "__tmt_margin_l > (long long)(__tmt_margin_r + 1LL); })");
  /* Operands named like the old temporaries are left alone; the reserved names refuse the form */
  margin_case(TMT_DOM_I32, TMT_OP_LT, 1, "0 < tmt_l_", "0 < ((int)(tmt_l_) - 1)",
              "__extension__ ({ int __tmt_margin_l = (0), __tmt_margin_r = (tmt_l_); __tmt_margin_r == (-__INT_MAX__ - 1) ? "
              "__tmt_margin_l < __tmt_margin_r : __tmt_margin_l < (int)(__tmt_margin_r - 1); })");
  margin_case(TMT_DOM_I32, TMT_OP_LT, 1, "0 < __tmt_margin_r", "0 < ((int)(__tmt_margin_r) - 1)", NULL);
  /* "//" inside a string is not a comment: the form is made */
  margin_case(TMT_DOM_I32, TMT_OP_LT, 2, "idx < (\"a//\"[i] + 4)", "idx < ((int)((\"a//\"[i] + 4)) + 1)",
              "__extension__ ({ int __tmt_margin_l = (idx), __tmt_margin_r = ((\"a//\"[i] + 4)); __tmt_margin_r == __INT_MAX__ ? "
              "__tmt_margin_l < __tmt_margin_r : __tmt_margin_l < (int)(__tmt_margin_r + 1); })");
  /* A comment in the expression, a replacement of another shape, another rule: no form */
  margin_case(TMT_DOM_U64, TMT_OP_LT, 2, "i < // why n", "i < // why ((unsigned long long)(n) + 1ULL)", NULL);
  margin_case(TMT_DOM_U64, TMT_OP_LT, 2, "i < n", "i <= n", NULL);
  margin_case(TMT_DOM_U64, TMT_OP_LT, 2, "i < n", "i < ((unsigned int)(n) + 1ULL)", NULL);
  margin_case(TMT_DOM_U64, TMT_OP_LT, 2, "i < n", "i < ((unsigned long long)(m) + 1ULL)", NULL);
  margin_case(TMT_DOM_U64, TMT_OP_LT, 1, "i < n", "i < ((unsigned long long)(n) + 1ULL)", NULL);
  /* Too long for the replacement buffer */
  char lhs[120], orig[256], repl[256];
  memset(lhs, 'v', sizeof(lhs) - 1);
  lhs[sizeof(lhs) - 1] = '\0';
  snprintf(orig, sizeof(orig), "%s < n", lhs);
  snprintf(repl, sizeof(repl), "%s < ((unsigned long long)(n) + 1ULL)", lhs);
  margin_case(TMT_DOM_U64, TMT_OP_LT, 2, orig, repl, NULL);
  /* cap: the form and its terminator fit exactly, or not */
  {
    tmt_mutant m;
    memset(&m, 0, sizeof(m));
    m.rule = TMT_RULE_CMP_MARGIN;
    m.dom = TMT_DOM_I32;
    m.orig_op = TMT_OP_LT;
    m.mut_op_or_mode = 2;
    snprintf(m.original, sizeof(m.original), "i < n");
    snprintf(m.replacement, sizeof(m.replacement), "i < ((int)(n) + 1)");
    char out[256];
    assert(tmt_margin_source_form(&m, out, sizeof(out)) == 0);
    size_t len = strlen(out);
    assert(tmt_margin_source_form(&m, out, len + 1) == 0);
    assert(tmt_margin_source_form(&m, out, len) != 0);
  }
  /* A form that the record holds goes through the rewrite; one that would fill the record is not
     made (the rewrite refuses a text that fills it: it may have been cut there). The names grow
     until the raw +1 replacement itself fills its record */
  {
    int made = 0, refused_after = 0;
    size_t longest = 0;
    for (int k = 1; k <= 220; k++) {
      /* the right operand grows one byte at a time, so every length of the form comes up */
      char lhs[] = "l", rhs[240];
      memset(rhs, 'r', (size_t)k);
      rhs[k] = '\0';
      tmt_mutant m;
      memset(&m, 0, sizeof(m));
      m.rule = TMT_RULE_CMP_MARGIN;
      m.dom = TMT_DOM_U64;
      m.orig_op = TMT_OP_LT;
      m.mut_op_or_mode = 2;
      snprintf(m.original, sizeof(m.original), "%s < %s", lhs, rhs);
      snprintf(m.replacement, sizeof(m.replacement), "%s < ((unsigned long long)(%s) + 1ULL)", lhs, rhs);
      char src[800];
      snprintf(src, sizeof(src), "int f(void) { return %s; }\n", m.original);
      m.start_off = (uint32_t)strlen("int f(void) { return ");
      m.end_off = m.start_off + (uint32_t)strlen(m.original);
      char form[256];
      if (tmt_margin_source_form(&m, form, sizeof(form)) == 0) {
        assert(strlen(form) < sizeof(m.replacement) - 1);
        if (strlen(form) > longest) longest = strlen(form);
        tmt_mutant formed = m;
        memcpy(formed.replacement, form, sizeof(formed.replacement));
        char *out_src = NULL;
        size_t out_len = 0;
        assert(tmt_apply_single_source_mutant(src, strlen(src), &formed, &out_src, &out_len) == 0);
        free(out_src);
        made++;
        assert(refused_after == 0); /* longer names do not make it again */
      } else {
        if (made > 0 && refused_after == 0) refused_after = k;
      }
      /* the raw replacement: rewritten while it is shorter than its record, refused once it fills it */
      char *out_src = NULL;
      size_t out_len = 0;
      bool whole = strlen(m.replacement) < sizeof(m.replacement) - 1;
      assert(tmt_mutant_texts_whole(&m) == whole);
      assert((tmt_apply_single_source_mutant(src, strlen(src), &m, &out_src, &out_len) == 0) == whole);
      free(out_src);
    }
    assert(made > 0 && refused_after > 0);
    /* every length comes up, so the longest form made is the one just short of filling the record */
    assert(longest == sizeof(((tmt_mutant *)0)->replacement) - 2);
  }
}

static void test_replay_eta(void) {
  worker_pool wp = { .progress_total = 15, .source_total = 14, .jobs = 2 };
  char line[512];
  wp_format_progress_line_locked(&wp, 0, line, sizeof(line));
  assert(!strstr(line, "source ETA"));
  wp_record_progress_locked(&wp, TMT_V_KILLED); /* probe */
  wp_record_replay_locked(&wp, 100, 90, 5);
  for (int i = 0; i < 8; i++) wp_record_replay_locked(&wp, 4, 3, 0.5);
  wp_format_progress_line_locked(&wp, 20, line, sizeof(line));
  assert(strstr(line, "source ETA ~12.0s")); /* five remain, three batches */
  assert(strstr(line, "last 8") && strstr(line, "build=3.00s") && strstr(line, "test=0.50s"));
  wp_record_replay_locked(&wp, 4, 3, 0.5);
  wp_format_progress_line_locked(&wp, 22, line, sizeof(line));
  assert(strstr(line, "source ETA ~8.0s")); /* four remain, two batches */
  for (int i = 0; i < 4; i++) wp_record_replay_locked(&wp, 2, 1, 0.5);
  wp_format_progress_line_locked(&wp, 30, line, sizeof(line));
  assert(!strstr(line, "source ETA"));
}

static void test_slow_baseline_note_and_exit_filter(void) {
  tmt_config cfg;
  tmt_config_init_defaults(&cfg);
  char buf[320];
  tmt_format_slow_baseline_note(&cfg, 60.0, 305.0, buf, sizeof(buf));
  assert(buf[0] == '\0');
  tmt_format_slow_baseline_note(&cfg, 75.5, 382.5, buf, sizeof(buf));
  assert(strstr(buf, "75.5s (>60s)") && strstr(buf, "382.5s (default 5s + 5x baseline)") &&
         strstr(buf, "--baseline-timeout is 120s (default)"));
  cfg.timeout_sec = 900.0;
  cfg.baseline_timeout_sec = 0.0;
  cfg.baseline_timeout_source = "--baseline-timeout";
  tmt_format_slow_baseline_note(&cfg, 320.0, 900.0, buf, sizeof(buf));
  assert(strstr(buf, "explicit --timeout") && strstr(buf, "unlimited (--baseline-timeout)"));

  tmt_config_init_defaults(&cfg);
  assert(tmt_ar_body_fits(0, 0) && tmt_ar_body_fits(2, 1) && tmt_ar_body_fits(2, 2));
  assert(!tmt_ar_body_fits(1, 1) && !tmt_ar_body_fits(UINT64_MAX, UINT64_MAX));
  assert(tmt_classify_test_exit(&cfg, 2, 0, "] Killed") == TMT_TEST_EXIT_ERROR);
  assert(tmt_classify_test_exit(&cfg, 0, 0, "Cannot allocate memory") == TMT_TEST_EXIT_PASS);
  assert(tmt_classify_test_exit(&cfg, 0, 0, NULL) == TMT_TEST_EXIT_PASS);
  assert(tmt_classify_test_exit(&cfg, 1, 0, NULL) == TMT_TEST_EXIT_KILLED);
  assert(tmt_classify_test_exit(&cfg, 126, 0, NULL) == TMT_TEST_EXIT_ERROR);
  assert(tmt_classify_test_exit(&cfg, 127, 0, NULL) == TMT_TEST_EXIT_ERROR);
  assert(tmt_classify_test_exit(&cfg, 0, SIGSEGV, NULL) == TMT_TEST_EXIT_KILLED);
  assert(tmt_classify_test_exit(&cfg, 0, SIGKILL, NULL) == TMT_TEST_EXIT_ERROR);
  assert(tmt_classify_test_exit(&cfg, 137, 0, NULL) == TMT_TEST_EXIT_ERROR);

  cfg.has_test_killed_exit = true;
  cfg.test_killed_exit_mask[0] = (1ULL << 19);
  assert(tmt_classify_test_exit(&cfg, 19, 0, NULL) == TMT_TEST_EXIT_KILLED);
  assert(tmt_classify_test_exit(&cfg, 1, 0, NULL) == TMT_TEST_EXIT_ERROR);
  assert(tmt_classify_test_exit(&cfg, 127, 0, NULL) == TMT_TEST_EXIT_ERROR);
  assert(tmt_classify_test_exit(&cfg, 0, SIGTERM, NULL) == TMT_TEST_EXIT_ERROR);

  tmt_config_init_defaults(&cfg);
  cfg.has_test_error_exit = true;
  cfg.test_error_exit_mask[0] = (1ULL << 2);
  assert(tmt_classify_test_exit(&cfg, 2, 0, NULL) == TMT_TEST_EXIT_ERROR);
  assert(tmt_classify_test_exit(&cfg, 1, 0, NULL) == TMT_TEST_EXIT_KILLED);
  assert(tmt_classify_test_exit(&cfg, 0, SIGABRT, NULL) == TMT_TEST_EXIT_KILLED);
  assert(tmt_classify_test_exit(&cfg, 0, SIGKILL, NULL) == TMT_TEST_EXIT_ERROR);
  assert(tmt_classify_test_exit(&cfg, 137, 0, NULL) == TMT_TEST_EXIT_ERROR);
}

/* Two mutants whose texts were cut to the same prefix differ in their parameter */
static void test_source_mutant_key(void) {
  tmt_mutant a, b;
  memset(&a, 0, sizeof(a));
  snprintf(a.file, sizeof(a.file), "f.c");
  a.rule = TMT_RULE_INT_THRESHOLD;
  snprintf(a.replacement, sizeof(a.replacement), "a_long_operand");
  a.param_u64 = 99;
  b = a;
  assert(cmp_source_mutant_key(&a, &b) == 0);
  b.param_u64 = 101;
  assert(cmp_source_mutant_key(&a, &b) < 0 && cmp_source_mutant_key(&b, &a) > 0);
  b = a;
  b.mut_op_or_mode = a.mut_op_or_mode + 1;
  assert(cmp_source_mutant_key(&a, &b) < 0 && cmp_source_mutant_key(&b, &a) > 0);
}

/* Sidecars of this build with sites are found whichever record names the site; another build's are not */
static void test_sidecar_sites(const char *dir) {
  char objs[640], path[700];
  snprintf(objs, sizeof(objs), "%s/objs", dir);
  mkdir(objs, 0700);
  snprintf(path, sizeof(path), "%s/o.tsv", objs);
  const char *const bodies[] = { "", "SITE2\t" FIELDS "\t-\n", "SITE\t" FIELDS "\t-\n" };
  for (size_t i = 0; i < sizeof(bodies) / sizeof(bodies[0]); i++) {
    FILE *f = fopen(path, "w");
    assert(f);
    fprintf(f, "OBJ\tx\nBUILD\t00000000000000ab\n%s", bodies[i]);
    fclose(f);
    assert(workdir_has_build_sidecar_sites(dir, 0xabULL) == (i > 0));
    assert(!workdir_has_build_sidecar_sites(dir, 0xacULL));
  }
  unlink(path);
}

static void test_environment_fingerprint(void) {
  assert(volatile_env("PWD=/x") && volatile_env("SHLVL=2") && volatile_env("_=/bin/sh") && volatile_env("TERM_SESSION_ID=1"));
  assert(!volatile_env("PWDX=1") && !volatile_env("CFLAGS=-O2") && !volatile_env("TEST_FULL=1") && !volatile_env("X=PWD="));
  assert(volatile_env("CI=true") && volatile_env("VSCODE_PID=1") && volatile_env("__CFBundleIdentifier=x"));
  assert(!volatile_env("CI_FULL=1") && !volatile_env("CIX=1") && !volatile_env("GITHUB=1") && !volatile_env("VSCODE=1"));
  tmt_strbuf one, two;
  sb_init(&one);
  sb_init(&two);
  assert(setenv("TMT_TEST_VARIABLE", "1", 1) == 0 && append_test_env_fingerprint(&one));
  assert(setenv("SHLVL", "99", 1) == 0 && append_test_env_fingerprint(&two));
  assert(strcmp(one.data, two.data) == 0);
  sb_free(&two);
  sb_init(&two);
  assert(setenv("TMT_TEST_VARIABLE", "2", 1) == 0 && append_test_env_fingerprint(&two));
  assert(strcmp(one.data, two.data) != 0);
  sb_free(&one);
  sb_free(&two);
  unsetenv("TMT_TEST_VARIABLE");
}

/* A run that judged nothing, or less than it was asked for, is not clean */
/* The sample of a pool's kills: never fewer than asked for, whatever their number */
static void test_recheck_sample(void) {
  for (int jobs = 2; jobs <= 32; jobs++) {
    for (size_t kills = 1; kills <= 5000; kills++) {
      size_t step = recheck_step(kills, jobs);
      assert(step >= 1);
      size_t judged = (kills - 1) / step + 1; /* the first and every step-th after it */
      assert(judged >= (kills < RECHECK_AT_LEAST ? kills : RECHECK_AT_LEAST));
      assert(kills > RECHECK_AT_LEAST || judged == kills);
      assert(judged >= kills / (size_t)(5 * jobs));
    }
  }
}

/* Which kills a passing control confirms, and that the checkpoint gets a kill only then */
static void test_kills_to_confirm(const char *dir) {
  static tmt_config cfg;
  tmt_config_init_defaults(&cfg);
  snprintf(cfg.checkpoint_path, sizeof(cfg.checkpoint_path), "%s/kills.ck", dir);
  tmt_mutant items[4];
  memset(items, 0, sizeof(items));
  for (int i = 0; i < 4; i++) {
    snprintf(items[i].id, sizeof(items[i].id), "%016x", i + 1);
    items[i].verdict = TMT_V_KILLED;
  }
  tmt_mutant_list list = {.items = items, .count = 4};
  uint32_t killers[4] = {1, 1 | KILLED_IN_POOL, 1 | KILLED_IN_COPY, 2};
  worker_pool wp;
  memset(&wp, 0, sizeof(wp));
  wp.cfg = &cfg;
  wp.ckpt_fp = "fp";
  wp.mutants = &list;
  wp.killers = killers;
  for (size_t i = 0; i < 4; i++) save_verdict(&wp, i);
  assert(access(cfg.checkpoint_path, F_OK) != 0);
  wp.jobs = 4;
  trust_kills(&wp, 1); /* other trials ran beside this control */
  assert(killers[0] == 1 && access(cfg.checkpoint_path, F_OK) != 0);
  wp.jobs = 1;
  trust_kills(&wp, 1);
  assert(!killers[0] && killers[1] == (1 | KILLED_IN_POOL) && killers[2] == (1 | KILLED_IN_COPY) && killers[3] == 2);
  tmt_mutant back[4];
  for (int round = 0; round < 2; round++) {
    memcpy(back, items, sizeof(back));
    for (int i = 0; i < 4; i++) back[i].verdict = 0;
    tmt_mutant_list loaded = {.items = back, .count = 4};
    assert(tmt_checkpoint_load(cfg.checkpoint_path, "fp", &loaded, false) == 0);
    assert(back[0].verdict == TMT_V_KILLED && back[3].verdict == 0);
    for (int i = 1; i < 3; i++) assert(back[i].verdict == (round ? (uint32_t)TMT_V_KILLED : 0u));
    confirm_kills_of(&wp, 1); /* the last control passed */
  }
  /* Out of memory for the record of what killed what: no kill is checked, so none is saved */
  wp.killers = NULL;
  save_verdict(&wp, 3);
  memset(&back[3].verdict, 0, sizeof(back[3].verdict));
  tmt_mutant_list loaded = {.items = back, .count = 4};
  assert(tmt_checkpoint_load(cfg.checkpoint_path, "fp", &loaded, false) == 0 && back[3].verdict == 0);
}

static void test_inconclusive_runs(void) {
  static tmt_config cfg;
  tmt_config_init_defaults(&cfg);
  cfg.quiet = true;
  tmt_mutant_list list = {0};
  tmt_mutant m;
  memset(&m, 0, sizeof(m));
  snprintf(m.file, sizeof(m.file), "f.c");
  m.verdict = TMT_V_IGNORED;
  tmt_mutant_list_push(&list, &m);
  tmt_stats stats;
  memset(&stats, 0, sizeof(stats));
  compute_stats(&list, &stats);
  note_inconclusive(&cfg, &list, false, &stats);
  assert(stats.incomplete == 0); /* all ignored: that is what was asked for */
  m.verdict = TMT_V_NON_VIABLE;
  snprintf(m.detail, sizeof(m.detail), "f.c:1: error: first");
  tmt_mutant_list_push(&list, &m);
  compute_stats(&list, &stats);
  note_inconclusive(&cfg, &list, false, &stats);
  assert(stats.incomplete == 1 && strstr(stats.incomplete_reason, "error: first"));
  m.verdict = TMT_V_UNREACHED;
  tmt_mutant_list_push(&list, &m);
  stats.incomplete_reason[0] = '\0';
  compute_stats(&list, &stats);
  note_inconclusive(&cfg, &list, false, &stats);
  assert(stats.incomplete == 0 && !stats.incomplete_reason[0]);
  note_inconclusive(&cfg, &list, true, &stats); /* no build copy could be used */
  assert(stats.incomplete == 1);
  tmt_mutant_list_free(&list);
}

/* What counts as sending a signal in the text of a file. A miss lets a mutant loose on every process of
   the user, so what is unclear counts */
static void test_signal_calls(void) {
  static const struct { const char *text, *call; } cases[] = {
    { "void f(int p) { kill(p, 9); }", "kill" },
    { "void f(int p) { killpg(p, 9); }", "killpg" },
    { "void f(void) { raise(9); }", "raise" },
    { "void f(void) { gsignal(9); }", "gsignal" },
    { "void f(int t) { pthread_kill(t, 9); }", "pthread_kill" },
    { "void f(int t) { tkill(t, 9); }", "tkill" },
    { "void f(int t) { tgkill(1, t, 9); }", "tgkill" },
    { "void f(int t) { pthread_sigqueue(t, 9, v); }", "pthread_sigqueue" },
    { "void f(int t) { syscall(SYS_kill, t, 9); }", "kill" },
    { "void f(int t) { syscall(__NR_tgkill, 1, t, 9); }", "tgkill" },
    { "void f(int t) { syscall(SYS_rt_sigqueueinfo, t, 9, 0); }", "rt_sigqueueinfo" },
    { "void f(int t) { syscall(SYS_rt_tgsigqueueinfo, 1, t, 9, 0); }", "rt_tgsigqueueinfo" },
    { "void f(int t) { syscall(SYS_getpid); }", NULL },
    { "void f(int t) { syscall(SYS_, t); }", NULL },
    /* the address of the function */
    { "int (*send)(int, int) = kill;", "kill" },
    { "struct ops o = { .stop = kill };", "kill" },
    { "struct ops o = { kill, 0 };", "kill" },
    { "void f(void) { use(&kill); }", "kill" },
    { "void f(void) { use(1, kill); }", "kill" },
    { "void f(int a) { g = a ? kill : mock; }", "kill" },
    { "void f(int a) { g = a ? mock : kill; }", "kill" },
    { "send_fn f(void) { return kill; }", "kill" },
    { "void f(void) { g = (send_fn)kill; }", "kill" },
    { "void f(void) { g = kill + 0; }", "kill" },
    { "void f(void) { g = *kill; }", "kill" },
    { "void f(struct s *o) { o->kill = kill; }", "kill" },
    { "#define SEND kill\n", "kill" },
    { "#define SEND(p) kill(p, 9)\n", "kill" },
    { "#define SEND kill", "kill" },
    { "int (*send)(int, int) = kill", "kill" },
    { "void f(void) { g = rt_tgsigqueueinfo; }", "rt_tgsigqueueinfo" },
    { "void f(void) { (void)kill; }", NULL },
    /* called through its address */
    { "void f(int p) { (*kill)(p, 9); }", "kill" },
    { "void f(int p) { (**kill)(p, 9); }", "kill" },
    { "void f(int p) { (&kill)(p, 9); }", "kill" },
    { "void f(int p) { (kill)(p, 9); }", "kill" },
    { "void f(int p) { return (*kill)(p, 9); }", "kill" },
    { "void f(int p) { (1 ? kill : 0)(p, 9); }", "kill" },
    { "void f(int p) { _Generic(p, int: kill)(p, 9); }", "kill" },
    /* after a preprocessor line */
    { "void f(int p) {\n#ifdef LOG\n  log_it();\n#endif\n  kill(p, 9);\n}", "kill" },
    { "void f(int p) {\n#ifdef HAVE_KILL\n  kill(p, 9);\n#endif\n}", "kill" },
    { "void f(int p) {\n#ifndef NO_KILL\n  kill(p, 9);\n#endif\n}", "kill" },
    { "void f(int p) {\n#if 1\n  kill(p, 9);\n#endif\n}", "kill" },
    { "void f(int p) {\n#if defined X\n  kill(p, 9);\n#endif\n}", "kill" },
    { "void f(int p) {\n#if X > \\\n  Y\n  kill(p, 9);\n#endif\n}", "kill" },
    { "void f(int p) {\n#if X\n#elif Y\n  kill(p, 9);\n#endif\n}", "kill" },
    { "void f(int p) {\n#if X\n#else\n  kill(p, 9);\n#endif\n}", "kill" },
    { "void f(int p) {\n#undef X\n  kill(p, 9);\n}", "kill" },
    { "void f(int p) {\n#pragma once\n  kill(p, 9);\n}", "kill" },
    { "void f(int p) {\n#pragma pack(push) \\\n  int\n  kill(p, 9);\n}", "kill" },
    { "void f(int p) {\n#include \"x.h\"\n  kill(p, 9);\n}", "kill" },
    { "void f(int p) {\n#include <sys/x>\n  kill(p, 9);\n}", "kill" },
    { "void f(int p) {\n#line 3\n  kill(p, 9);\n}", "kill" },
    { "void f(int p) {\n#error don't\n  kill(p, 9);\n}", "kill" },
    { "void f(int p) {\n#\n  kill(p, 9);\n}", "kill" },
    { "void f(int p) {\n#endif /* X\n */\n  kill(p, 9);\n}", "kill" },
    { "void f(int p) {\n#endif // int\n  kill(p, 9);\n}", "kill" },
    { "void f(int p) {\n#define T int\n  kill(p, 9);\n}", "kill" },
    { "void f(int p) {\n#define T\n  kill(p, 9);\n}", "kill" },
    { "void f(int p) {\n  /* a */ # /* b */ ifdef X\n  kill(p, 9);\n}", "kill" },
    { "void f(int p) {\n%:ifdef X\n  kill(p, 9);\n}", "kill" },
    { "void f(int p) {\r\n#ifdef X\r\n  kill(p, 9);\r\n}", "kill" },
    { "void f(int t) {\n#ifdef X\n  syscall(\n#endif\n  SYS_kill, t, 9);\n}", "kill" },
    { "#endif\nkill(p, 9);", "kill" },
    { "x = g ?\n#ifdef X\nkill : mock;", "kill" },
    { "uint8_t kill\n#ifdef X\n(p, 9);", "kill" },
    { "#pragma omp parallel if(kill(p, 9))\n", "kill" },
    { "#pragma weak send = kill\n", "kill" },
    { "#ifdef kill\n#endif\n#undef kill\n#include <sys/kill.h>\n#if defined(kill)\n#endif\n", NULL },
    /* the body of a macro */
    { "#define SEND \\\n  kill\n", "kill" },
    { "#define SEND(p) do { \\\n  x(); \\\n  kill(p, 9); \\\n} while (0)\n", "kill" },
    { "#define SEND ::kill\n", "kill" },
    { "#define SEND WRAP kill\n", "kill" },
    { "#define SEND wrap kill\n", "kill" },
    { "#define SEND /*\n*/ kill\n", "kill" },
    { "#define SEND (void)kill\n", "kill" },
    { "%:define SEND kill\n", "kill" },
    { "# define SEND kill\n", "kill" },
    { "#define SEND(x) x##_y kill\n", "kill" },
    { "#define kill(p, s) stub(p, s)\n", NULL },
    { "#define kill stub\n", NULL },
    { "#define STOP(p) (p)->kill(p)\n", NULL },
    { "#define KILL_DECL int kill(int, int);\n", NULL },
    { "#define SEND\nint kill(int, int);", NULL },
    /* a line that goes on */
    { "void f(int p) { ki\\\nll(p, 9); }", "kill" },
    { "void f(int p) { ki\\\r\nll(p, 9); }", "kill" },
    { "void f(int p) { ki\\ \t\nll(p, 9); }", "kill" },
    { "void f(int p) { k\\\ni\\\nl\\\nl(p, 9); }", "kill" },
    { "// a comment \\\nkill(1, 9);\n", NULL },
    { "const char *s = \"a \\\n kill(1, 9)\";", NULL },
    { "void f(int p) { // ends\\\\n\nkill(p, 9); }", "kill" },
    { "void f(int p) { s = \"\\\\\"; kill(p, 9); }", "kill" },
    { "void f(int p) { \"open\\\\\nkill(p, 9); }", NULL }, /* a line that goes on, inside the string */
    { "void f(int p) { \"open\nkill(p, 9); }", "kill" },
    /* digit separators and character constants */
    { "void f(int p) { if (p > 1'000) kill(p, 9); }", "kill" },
    { "void f(int p) { if (p > 0xff'ff'00) kill(p, 9); }", "kill" },
    { "void f(int p) { if (p > 1.0'1 && x) kill(p, 9); }", "kill" },
    { "void f(int p) { if (p > '\\'') kill(p, 9); }", "kill" },
    { "void f(int p) { if (p > L'\"') kill(p, 9); }", "kill" },
    { "void f(int p) { c = 1 'kill(p, 9)'; }", NULL },
    /* a macro in front */
    { "void f(int p) { IGNORE_RESULT kill(p, 9); }", "kill" },
    { "void f(int p) { ignore_result kill(p, 9); }", "kill" },
    { "void f(int p) { RETURN kill; }", "kill" },
    { "pid_t kill(int, int);", "kill" }, /* pid_t may be a macro too */
    /* C++ */
    { "void f(int p) { ::kill(p, 9); }", "kill" },
    { "int f(int p) { return ::kill(p, 9); }", "kill" },
    { "void f(int p) { IGNORE ::kill(p, 9); }", "kill" },
    { "void f(int p) { x = p ? 1 : ::kill(p, 9); }", "kill" },
    { "void f() { std::raise(9); }", "raise" },
    { "bool f(int p) { return p > 1 and kill(p, 9); }", "kill" },
    { "bool f(int p) { return not kill(p, 9); }", "kill" },
    { "bool f(int p) { return bool(kill(p, 0)); }", "kill" },
    { "int f(int p) { return::kill(p, 0); }", "kill" },
    { "void f(int p) { if (p) g(); else::kill(p, 0); }", "kill" },
    { "void f(int p) { do::kill(p, 0); while (0); }", "kill" },
    { "void f(int p) { switch (p) { case::kill(1, 0): ; } }", "kill" },
    { "void f(int p) { IGNORE::kill(p, 9); }", "kill" },
    { "namespace other { using ::kill; } void f(int p) { other::kill(p, 0); }", "kill" },
    { "using::kill;", "kill" },
    { "void f(int p) { other::kill(p, 0); }", "kill" }, /* the using may stand in a header */
    { "void f(int p) { a::b::kill(p, 0); }", "kill" },
    { "void f(int p) { x = (int)other::kill(p, 0); }", "kill" },
    { "void f(void) { send = other::kill; }", "kill" },
    { "void f(void) { send = &other::kill; }", "kill" },
    { "#define SEND other::kill\n", "kill" },
    { "void f(int p) { Foo::kill(p); }", "kill" }, /* a static member is not told apart */
    { "void f() { std::raise (9); std::string s; }", "raise" },
    { "void Process::kill() { done = true; }", NULL },
    { "int Process::kill(int sig) { return sig; }", NULL },
    { "struct Kill { static void kill(); }; void Kill::kill() {}", NULL },
    { "void f(Process &p) { p.kill(); }", NULL },
    { "void f(Process *p) { p->raise(); }", NULL },
    { "void f(int p) { while (p-->kill(p, 9)); }", "kill" },
    { "void f(int p) { g(p...kill(p, 9)); }", "kill" },
    { "auto s = R\"(\n/*\n)\"; void f(int p) { kill(p, 9); }", "kill" },
    { "auto s = u8R\"x(\n)\" \" /*\n)x\"; void f(int p) { kill(p, 9); }", "kill" },
    { "auto s = R\"(kill(1, 9))\";", NULL },
    { "#define R\nchar *s = R\"(\"; void f(int p) { kill(p, 9); } // )\"", "kill" }, /* C: R is a macro */
    /* other things of that name */
    { "int kill(int, int);", NULL },
    { "extern int raise(int sig);", NULL },
    { "static void kill(struct x *p) { p->done = 1; }", NULL },
    { "struct x *kill(int);", NULL },
    { "char *kill(int);", NULL },
    { "int (kill)(int, int);", NULL },
    { "struct ops { int (*kill)(int, int); void (*raise)(int); };", NULL },
    { "struct ops { struct x *kill; uint8_t raise; enum e tkill; };", NULL },
    { "struct kill { int a; }; struct kill *p;", NULL },
    { "void f(void) { goto kill; kill: return; }", NULL },
    { "struct s { int raise; }; int f(struct s *p) { return p->raise + 1; }", NULL },
    { "int f(void) { return overkill(1) + kill_all(2) + SIGKILL; }", NULL },
    { "/* kill(1, 9) */ // raise(9)\nconst char *s = \"kill(1, 9)\";", NULL },
    { "", NULL },
    { "\\", NULL },
    { "#", NULL },
    { "#define", NULL },
    /* a variable or a constant of that name is not told apart from the function: another scope may use
       the function */
    { "bool kill; void f(void) { if (kill) g(kill); kill = false; }", "kill" },
    { "void f(bool kill) { g(kill); }", "kill" },
    { "enum act { spare, kill }; int f(int a) { return g(a, kill); }", "kill" },
    { "struct o { int kill; }; int (*send)(int, int) = kill;", "kill" },
    { "void f(int kill) {} void g(void) { send = kill; }", "kill" },
    { "void f(void) { bool kill; } void g(void) { send = kill; }", "kill" },
    { "enum act { kill_it, kill }; void f(int p) { kill(p, 9); }", "kill" },
    { "bool raise; void f(int p) { kill(p, 9); }", "kill" },
    { "void f(bool kill) { (kill)(1, 9); }", "kill" },
    { "void f(bool kill) { syscall(SYS_kill, kill, 9); }", "kill" },
    { "int f(int a, int *m) { return a ? m[1] : kill(1, 9); }", "kill" },
    { "enum act a; struct ops o = { kill, 0 };", "kill" },
  };
  for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
    const char *got = tmt_source_signal_call(cases[i].text);
    if (!got != !cases[i].call || (got && strcmp(got, cases[i].call) != 0)) {
      fprintf(stderr, "'%s': %s, expected %s\n", cases[i].text, got ? got : "none", cases[i].call ? cases[i].call : "none");
      assert(0);
    }
  }
}

/* What stands before a call on lines of its own does not hide it, wherever the call stands (the rows of
   verification/pict/signal_text.tsv cross these with the forms of the call) */
static void test_signal_text_table(void) {
  static const struct { const char *name, *text; } before[] = {
    { "statement", "x = 1;" }, { "ifdef", "#ifdef KILL" }, { "if_number", "#if 1" }, { "else", "#else" },
    { "endif", "#endif" }, { "undef", "#undef X" }, { "pragma", "#pragma GCC int" }, { "include", "#include <a.h>" },
    { "define", "#define X int" }, { "define_continued", "#define X \\\n  int" }, { "comment", "// it's" },
    { "separator", "if (p > 1'000)" }, { "macro", "IGNORE_RESULT" }, { "same_name", "{ int kill; }" },
  }, call[] = {
    { "call", "kill(p, 9);" }, { "indirect", "(*kill)(p, 9);" }, { "parenthesized", "(kill)(p, 9);" },
    { "spliced", "ki\\\nll(p, 9);" }, { "pointer", "send = kill;" }, { "number", "syscall(SYS_kill, p, 9);" },
    { "global", "::kill(p, 9);" }, { "scoped", "other::kill(p, 9);" }, { "after_return", "return::kill(p, 9);" },
    { "spaced", "kill /* a */\n (p, 9);" },
  }, line_end[] = { { "lf", "\n" }, { "crlf", "\r\n" } };
  FILE *table = fopen("verification/pict/signal_text.tsv", "r");
  assert(table);
  char row[200], names[3][40], text[600];
  assert(fgets(row, sizeof(row), table));
  int rows = 0;
  while (fgets(row, sizeof(row), table)) {
    assert(sscanf(row, "%39s %39s %39s", names[0], names[1], names[2]) == 3);
    size_t b = 0, c = 0, e = 0;
    while (b < sizeof(before) / sizeof(before[0]) && strcmp(before[b].name, names[0]) != 0) b++;
    while (c < sizeof(call) / sizeof(call[0]) && strcmp(call[c].name, names[1]) != 0) c++;
    while (e < 2 && strcmp(line_end[e].name, names[2]) != 0) e++;
    assert(b < sizeof(before) / sizeof(before[0]) && c < sizeof(call) / sizeof(call[0]) && e < 2);
    size_t n = 0;
    const char *parts[] = { "void f(int p) {\n", before[b].text, "\n", call[c].text, "\n}\n" };
    for (size_t i = 0; i < sizeof(parts) / sizeof(parts[0]); i++) {
      for (const char *s = parts[i]; *s; s++) {
        if (*s == '\n' && e == 1) text[n++] = '\r';
        text[n++] = *s;
        assert(n + 2 < sizeof(text));
      }
    }
    text[n] = '\0';
    const char *got = tmt_source_signal_call(text);
    if (!got || strcmp(got, "kill") != 0) {
      fprintf(stderr, "%s: nothing found in '%s'\n", row, text);
      assert(0);
    }
    rows++;
  }
  fclose(table);
  assert(rows > 100);
}

/* A file that cannot be read is refused like one that sends signals; what tmt:ignore covers does not count */
static void test_signal_targets(const char *dir) {
  static const struct { const char *name, *text; size_t len; const char *detail; } files[] = {
    { "plain.c", "int f(int a) { return a < 3; }\n", 31, NULL }, /* first: the files after it are checked too */
    { "gone.c", NULL, 0, "signal code: the file cannot be checked (--allow-signal-code)" },
    { "nul.c", "int f;\0kill(1, 9);\n", 20, "signal code: the file cannot be checked (--allow-signal-code)" },
    { "sends.c", "void f(int p) { raise(p); }\n", 28, "signal code: the file calls raise() (--allow-signal-code)" },
  };
  enum { FILES = sizeof(files) / sizeof(files[0]) };
  char path[700], root[PATH_MAX], err[512] = "";
  assert(realpath(dir, root));
  for (int i = 0; i < FILES; i++) {
    snprintf(path, sizeof(path), "%s/%s", dir, files[i].name);
    if (files[i].text) assert(tmt_write_file_atomic(path, files[i].text, files[i].len) == 0);
  }
  static tmt_config cfg;
  tmt_config_init_defaults(&cfg);
  /* One mutant or two of a file, a relative or an absolute path, with and without a mutant that may run */
  for (int row = 0; row < 16; row++) {
    const bool allow = row & 1, with_plain = row & 2, absolute = row & 4;
    const int each = row & 8 ? 2 : 1;
    cfg.allow_signal_code = allow;
    tmt_mutant items[2 * FILES];
    memset(items, 0, sizeof(items));
    for (int i = 0; i < each * FILES; i++) {
      const char *name = files[i / each].name;
      if (absolute) assert((size_t)snprintf(items[i].file, sizeof(items[i].file), "%s/%s", root, name) < sizeof(items[i].file));
      else snprintf(items[i].file, sizeof(items[i].file), "%s", name);
      if (!files[i / each].detail && !with_plain) items[i].verdict = TMT_V_IGNORED;
    }
    tmt_mutant_list list = { items, (size_t)(each * FILES), (size_t)(each * FILES) };
    const uint32_t want = allow ? TMT_SIGNAL_RUN_ALL : with_plain ? TMT_SIGNAL_SKIP_SOME : TMT_SIGNAL_REFUSE_RUN;
    /* list passes no buffer: it has nothing to refuse */
    if (row < 8) assert(tmt_refuse_signal_targets(&cfg, absolute ? "/nowhere" : dir, NULL, &list, err, sizeof(err)) == want);
    else assert(tmt_refuse_signal_targets(&cfg, absolute ? "/nowhere" : dir, NULL, &list, NULL, 0) == want);
    for (int i = 0; i < each * FILES; i++) {
      const char *detail = files[i / each].detail;
      const bool refused = detail && !allow;
      assert(items[i].verdict == (refused || (!detail && !with_plain) ? TMT_V_IGNORED : 0u));
      assert(!items[i].suppressed == !refused);
      assert(strcmp(items[i].detail, refused ? detail : "") == 0);
      assert(strcmp(items[i].evidence, refused ? "static" : "") == 0);
    }
    if (row < 8 && want == TMT_SIGNAL_REFUSE_RUN) assert(strstr(err, "all 3 mutants") && strstr(err, "gone.c cannot be read"));
    else assert(!err[0]);
    err[0] = '\0';
  }
  /* A path too long to open */
  char deep[PATH_MAX];
  memset(deep, 'd', sizeof(deep));
  deep[0] = '/';
  deep[sizeof(deep) - 1] = '\0';
  cfg.allow_signal_code = false;
  tmt_mutant one;
  memset(&one, 0, sizeof(one));
  snprintf(one.file, sizeof(one.file), "plain.c");
  tmt_mutant_list list = { &one, 1, 1 };
  assert(tmt_refuse_signal_targets(&cfg, deep, NULL, &list, NULL, 0) == TMT_SIGNAL_REFUSE_RUN && one.verdict == TMT_V_IGNORED);
}

/* The record tmt-cc leaves of each compile. Whatever is wrong with it, it does not say "no signal" */
static void test_compile_records(const char *dir) {
#define REC(id, first, count, call, file) id "\t" first "\t" count "\t" call "\t" file "\n"
#define ID "00000000000000ab"
#define OTHER_ID "00000000000000ac"
  static const char whole[] = REC(ID, "00000000", "00000003", "-", "a.c") REC(ID, "80000000", "00000002", "-", "a.c")
                              REC(ID, "00000003", "00000001", "kill", "b.c");
  static const char *const unknown = "";
  static const struct { const char *text; const char *file; uint32_t site; const char *call; } cases[] = {
    { whole, "a.c", 0, NULL }, { whole, "a.c", 2, NULL }, { whole, "a.c", 0x80000001u, NULL },
    { whole, "a.c", 3, "" }, { whole, "a.c", 0x80000002u, "" }, { whole, "a.c", 0x7fffffffu, "" },
    { whole, "b.c", 3, "kill" }, { whole, "b.c", 9, "kill" }, { whole, "c.c", 0, "" }, { whole, "a.", 0, "" },
    { NULL, "a.c", 0, "" }, { "", "a.c", 0, "" }, { "\n", "a.c", 0, "" },
    /* another build in the same work directory */
    { REC(OTHER_ID, "00000000", "00000001", "kill", "a.c") REC(ID, "00000000", "00000001", "-", "a.c"), "a.c", 0, NULL },
    { REC(OTHER_ID, "00000000", "00000001", "-", "a.c"), "a.c", 0, "" },
    /* a second object of the file whose text was another one, and one whose record is gone */
    { REC(ID, "00000000", "00000001", "-", "a.c") REC(ID, "00000001", "00000001", "raise", "a.c"), "a.c", 0, "raise" },
    { REC(ID, "00000000", "00000001", "-", "a.c"), "a.c", 1, "" },
    { REC(ID, "00000000", "00000001", "?", "a.c"), "a.c", 0, "" },
    { REC(ID, "00000000", "00000000", "-", "a.c"), "a.c", 0, "" },
    { REC(ID, "fffffffe", "00000002", "-", "a.c"), "a.c", 0xffffffffu, NULL },
    { REC(ID, "fffffffe", "00000002", "-", "a.c"), "a.c", 0, "" },
    { REC(ID, "00000000", "00000001", "-", "a dir/a.c"), "a dir/a.c", 0, NULL },
    /* a damaged line, also one of another file: it may have been this one's */
    { REC(ID, "00000000", "00000001", "-", "a.c") REC(ID, "00000001", "00000001", "stop", "b.c"), "a.c", 0, "" },
    { REC(ID, "00000000", "00000001", "-", "a.c") REC(ID, "00000001", "00000001", "-", ""), "a.c", 0, "" },
    { REC(ID, "00000000", "00000001", "-", "a.c") REC(ID, "1", "00000001", "-", "b.c"), "a.c", 0, "" },
    { REC(ID, "00000000", "00000001", "-", "a.c") REC(ID, "0000000G", "00000001", "-", "b.c"), "a.c", 0, "" },
    { REC(ID, "00000000", "00000001", "-", "a.c") "\n", "a.c", 0, "" },
    { REC(ID, "00000000", "00000001", "-", "a.c") ID "\tkill\tb.c\n", "a.c", 0, "" }, /* the lines of an older tmtc */
  };
  for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
    const tmt_compile_checks checks = { cases[i].text, cases[i].text ? strlen(cases[i].text) : 0, 0xab };
    const char *got = tmt_compiled_signal_call(&checks, cases[i].file, cases[i].site), *want = cases[i].call;
    if (!got != !want || (got && strcmp(got, want) != 0)) {
      fprintf(stderr, "record %zu, %s:%u: %s, expected %s\n", i, cases[i].file, cases[i].site, got ? got : "none", want ? want : "none");
      assert(0);
    }
  }
  /* Cut after every byte, and with a NUL at every place: never "no signal" where the whole record is not */
  char text[sizeof(whole)];
  const size_t len = sizeof(whole) - 1, first_line = strcspn(whole, "\n") + 1, second_line = first_line * 2;
  for (size_t cut = 0; cut <= len; cut++) {
    memcpy(text, whole, cut);
    text[cut] = '\0';
    const tmt_compile_checks checks = { text, cut, 0xab };
    const bool lines = cut == first_line || cut == second_line || cut == len;
    const char *got = tmt_compiled_signal_call(&checks, "a.c", 0);
    assert(lines ? !got : got && !got[0]);
    got = tmt_compiled_signal_call(&checks, "b.c", 3);
    assert(got && strcmp(got, cut == len ? "kill" : unknown) == 0);
    if (cut == len) break;
    memcpy(text, whole, sizeof(whole));
    text[cut] = '\0';
    const tmt_compile_checks holed = { text, len, 0xab };
    got = tmt_compiled_signal_call(&holed, "a.c", 0);
    assert(got && !got[0]);
  }
  /* The targets: a source with no record is refused, one read by tmtc itself (a header, a pr-revert) needs none */
  char path[700];
  snprintf(path, sizeof(path), "%s/recorded.c", dir);
  assert(tmt_write_file_atomic(path, "int f;\n", 7) == 0);
  static tmt_config cfg;
  tmt_config_init_defaults(&cfg);
  static const char record[] = REC(ID, "00000000", "00000001", "-", "recorded.c");
  const tmt_compile_checks good = { record, sizeof(record) - 1, 0xab }, gone = { NULL, 0, 0xab };
  for (int row = 0; row < 8; row++) {
    const bool lost = row & 1, direct = row & 2, copy = row & 4; /* copy: a second object without a record */
    tmt_mutant items[3];
    memset(items, 0, sizeof(items));
    for (int i = 0; i < 3; i++) {
      snprintf(items[i].file, sizeof(items[i].file), "recorded.c");
      items[i].probe_eligible = !direct;
      items[i].site_id = direct ? TMT_RT_MAX_SITES : copy && i == 2 ? 1 : 0;
    }
    tmt_mutant_list list = { items, 3, 3 };
    const bool refused = !direct && (lost || copy);
    assert(tmt_refuse_signal_targets(&cfg, dir, lost ? &gone : &good, &list, NULL, 0) ==
           (refused ? TMT_SIGNAL_REFUSE_RUN : TMT_SIGNAL_RUN_ALL));
    for (int i = 0; i < 3; i++) {
      assert(tmt_mutant_held_for_signals(&items[i]) == refused);
      assert(!refused || strstr(items[i].detail, "no whole record"));
    }
  }
#undef REC
#undef ID
#undef OTHER_ID
}

/* When a run that judged nothing may write a baseline: only when a tmt:ignore covers every mutant */
static void test_baseline_of_an_unjudged_run(const char *dir) {
  char path[700], err[256];
  snprintf(path, sizeof(path), "%s/kept.tsv", dir);
  static const char kept[] = "# targeted-mutation-c baseline schema 2\nBLV2\t0123456789abcdef\ta.c\tf\tcmp-boundary\ta\tb\tbaseline\n";
  static const uint32_t others[] = { TMT_V_KILLED, TMT_V_INPUT_GAP, TMT_V_IGNORED, TMT_V_UNREACHED, TMT_V_NON_VIABLE };
  for (size_t other = 0; other < sizeof(others) / sizeof(others[0]); other++) {
    for (int row = 0; row < 16; row++) {
      const bool signal_code = row & 1, diagnostic = row & 2, replace = row & 4, none = row & 8;
      assert(tmt_write_file_atomic(path, kept, sizeof(kept) - 1) == 0);
      tmt_mutant items[2];
      memset(items, 0, sizeof(items));
      snprintf(items[0].id, sizeof(items[0].id), "0123456789abcdef");
      snprintf(items[0].detail, sizeof(items[0].detail), "%s", signal_code ? "signal code: the file calls kill()" : "a reason");
      items[0].verdict = TMT_V_IGNORED;
      snprintf(items[1].id, sizeof(items[1].id), "fedcba9876543210");
      items[1].verdict = others[other];
      tmt_mutant_list list = { items, none ? 0 : 2, 2 };
      tmt_stats stats;
      memset(&stats, 0, sizeof(stats));
      stats.diagnostic_complete = diagnostic;
      compute_stats(&list, &stats);
      const bool judged = others[other] == TMT_V_KILLED || others[other] == TMT_V_INPUT_GAP;
      const bool writes = !none && (judged || (others[other] == TMT_V_IGNORED && !signal_code && !diagnostic));
      assert((tmt_baseline_write(path, &list, replace, &stats, err, sizeof(err)) == 0) == writes);
      size_t len = 0;
      char *now = tmt_read_file(path, &len);
      assert(now);
      /* Without --replace-baseline the entry of a mutant that was not judged stays */
      assert((strstr(now, "BLV2\t0123456789abcdef\t") != NULL) == (!writes || !replace));
      assert(writes || (len == sizeof(kept) - 1 && memcmp(now, kept, len) == 0));
      free(now);
    }
  }
}

int main(int argc, char **argv) {
  static tmt_config loaded;
  loaded.build_timeout_sec = 123;
  loaded.baseline_timeout_sec = 456;
  FILE *warning = tmpfile();
  int saved = dup(STDERR_FILENO);
  assert(warning && saved >= 0 && dup2(fileno(warning), STDERR_FILENO) >= 0);
  note_machine_load(&loaded);
  fflush(stderr);
  assert(dup2(saved, STDERR_FILENO) >= 0);
  close(saved);
  rewind(warning);
  char line[512];
  assert(fgets(line, sizeof(line), warning));
  assert(strstr(line, "--build-timeout 123") && strstr(line, "--baseline-timeout 456"));
  fclose(warning);
  test_signal_calls();
  test_signal_text_table();
  test_slow_baseline_note_and_exit_filter();
  tmt_proc_result child;
  assert(tmt_runner_exec(NULL, "true", "/dev/null/missing", NULL, 5, 1, false, &child) != 0);
  assert(child.spawn_failed && child.failure_errno == ENOTDIR && strcmp(child.failure_step, "chdir") == 0);
  assert(tmt_runner_exec(NULL, "exit 126", ".", NULL, 5, 1, false, &child) == 0);
  assert(!child.spawn_failed && child.exit_code == 126);
  test_replay_eta();
  test_margin_type_definition();
  test_multiline_source_mutant();
  test_margin_source_form();
  assert(argc == 2);
  const char *dir = argv[1];
  test_signal_targets(dir);
  test_compile_records(dir);
  {
    char path[1024];
    char failed[PATH_MAX];
    tmt_strbuf fp = {0};
    tmt_mutant_list empty = {0};
    assert(append_external_includes_fingerprint(dir, 42, dir, &empty, true, NULL, failed, &fp));
    snprintf(path, sizeof(path), "%s/header-contexts", dir);
    assert(tmt_write_file_atomic(path, "not a directory", 15) == 0);
    assert(!append_external_includes_fingerprint(dir, 42, dir, &empty, true, NULL, failed, &fp));
    assert(unlink(path) == 0 && mkdir(path, 0700) == 0);
    tmt_header_context_record(dir, 42, "/removed.c", "/", "/removed.c", NULL, 0);
    assert(append_external_includes_fingerprint(dir, 42, dir, &empty, true, NULL, failed, &fp));
    snprintf(path, sizeof(path), "%s/header-contexts/000000000000002a-%064d", dir, 1);
    assert(tmt_write_file_atomic(path, "broken", 6) == 0);
    assert(!append_external_includes_fingerprint(dir, 42, dir, &empty, true, NULL, failed, &fp));
    assert(unlink(path) == 0 && mkdir(path, 0700) == 0);
    assert(!append_external_includes_fingerprint(dir, 42, dir, &empty, true, NULL, failed, &fp));
    sb_free(&fp);
  }
  test_baseline_of_an_unjudged_run(dir);
  test_source_mutant_key();
  test_sidecar_sites(dir);
  test_environment_fingerprint();
  test_inconclusive_runs();
  test_recheck_sample();
  test_kills_to_confirm(dir);
  {
    static tmt_config cfg;
    tmt_config_init_defaults(&cfg);
    cfg.quiet = cfg.source_only = true;
    cfg.jobs = 2;
    cfg.only_rule_count = cfg.include_count = 1;
    strcpy(cfg.only_rules[0], "comparison-boundary");
    strcpy(cfg.include_globs[0], "oom.c");
    strcpy(cfg.build_cmd, "true");
    strcpy(cfg.test_cmd, "grep -q 'x < 3' oom.c && grep -q 'y < 4' oom.c");
    snprintf(cfg.project_dir, sizeof(cfg.project_dir), "%s/oom", dir);
    assert(mkdir(cfg.project_dir, 0700) == 0);
    char path[600];
    snprintf(path, sizeof(path), "%s/oom.c", cfg.project_dir);
    FILE *src = fopen(path, "w");
    assert(src);
    fputs("int f(int x) { return x < 3; }\nint g(int y) { return y < 4; }\n", src);
    assert(fclose(src) == 0);
    for (int recheck = 0; recheck < 2; recheck++) {
      tmt_mutant_list list = {0};
      tmt_stats stats;
      fail_calloc_in = recheck ? "recheck_parallel_kills" : "run_analyze";
      fail_width = recheck ? sizeof(bool) : sizeof(uint32_t);
      int rc = tmt_run_analyze(&cfg, &list, &stats);
      assert(!fail_calloc_in && list.count == 2);
      if (recheck) {
        assert(rc == 0 && stats.killed == 2 && stats.source_replays == 4);
      } else {
        assert(rc == 1 && stats.baseline_failed && strstr(stats.baseline_error, "out of memory"));
        assert(!stats.killed && !stats.source_replays);
      }
      tmt_mutant_list_free(&list);
    }
    /* A failed append must neither consume nor create a partial checkpoint. */
    cfg.jobs = 1;
    cfg.checkpoint_reset_on_mismatch = true;
    snprintf(cfg.checkpoint_path, sizeof(cfg.checkpoint_path), "%s/oom.ck", dir);
    for (int pass = 0; pass < 4; pass++) {
      tmt_mutant_list list = {0};
      tmt_stats stats;
      fail_source_marker = pass == 0 || pass == 2;
      fail_project_entry = pass == 3;
      size_t len = 0;
      char *before = tmt_read_file(cfg.checkpoint_path, &len);
      assert(tmt_run_analyze(&cfg, &list, &stats) == 0);
      assert(!fail_source_marker && !fail_project_entry && stats.source_replays == 2 && stats.killed == 2);
      if (pass == 0) assert(file_size(cfg.checkpoint_path) == -1);
      if (pass == 1) assert(file_size(cfg.checkpoint_path) > 0);
      if (pass >= 2) {
        size_t after_len = 0;
        char *after = tmt_read_file(cfg.checkpoint_path, &after_len);
        assert(before && after && len == after_len && !memcmp(before, after, len));
        free(after);
      }
      free(before);
      tmt_mutant_list_free(&list);
    }
  }
  /* SITE2: the site's tmt:ignore directives as a spec ("<entries>\x1e<reason>", joined by \x1f) */
  expect_site(dir, "SITE2\t" FIELDS "\t-", 0, "", "");
  expect_site(dir, "SITE2\t" FIELDS "\t*\x1e" "equivalent", 1, "*\x1e" "equivalent", "equivalent");
  expect_site(dir, "SITE2\t" FIELDS "\tcomparison-boundary\x1e" "boundary only", 0,
              "comparison-boundary\x1e" "boundary only", "");
  expect_site(dir, "SITE2\t" FIELDS "\t*@11\x1e" "x\x1f*@10\x1e" "here", 1, "*@11\x1e" "x\x1f*@10\x1e" "here", "here");
  /* SITE (before 0.4.0): any reason ignores the whole site, taken as it is */
  expect_site(dir, "SITE\t" FIELDS "\t-", 0, "", "");
  expect_site(dir, "SITE\t" FIELDS "\t equivalent", 1, "*\x1e" "equivalent", "equivalent");
  expect_site(dir, "SITE\t" FIELDS "\tabc", 1, "*\x1e" "abc", "abc");
  /* A reason that reads as a selector is still a reason */
  expect_site(dir, "SITE\t" FIELDS "\t[equivalent] proof", 1, "*\x1e" "[equivalent] proof", "[equivalent] proof");
  expect_site(dir, "SITE\t" FIELDS, 0, "", "");
  /* A record cut short (no expression) is not a site */
  write_manifest(dir, "SITE2\t1\t1\t3\t1\t10\t15\t12\t13\t10\t11\t14\t15\t2\t10\t1\t1\t1\t0\t0000000000000005\tf.c\tf\n");
  tmt_site_list cut = {0};
  uint64_t cut_bid = 0;
  bool cut_mismatch = false;
  int cut_count = 0;
  assert(load_manifests(dir, 0xabULL, &cut_bid, &cut, &cut_mismatch, &cut_count) == 0 && cut.count == 0);
  tmt_site_list_free(&cut);
  /* A later checkpoint record replaces an earlier one whole: a sanitizer kill drops the survivor's
     witness */
  char ck[700];
  snprintf(ck, sizeof(ck), "%s/ck.jsonl", dir);
  FILE *cf = fopen(ck, "w");
  assert(cf);
  fprintf(cf, "FP2\tfp1\nRES\tabc\t%u\treplayed\tadd input where lhs == 5\tdiverged\t.\nRES\tabc\t%u\tsanitizer\t-\t-\t.\n",
          (unsigned)TMT_V_INPUT_GAP, (unsigned)TMT_V_KILLED);
  fclose(cf);
  tmt_mutant_list ml = {0};
  tmt_mutant mm;
  memset(&mm, 0, sizeof(mm));
  snprintf(mm.id, sizeof(mm.id), "abc");
  tmt_mutant_list_push(&ml, &mm);
  assert(tmt_checkpoint_load(ck, "fp1", &ml, false) == 0);
  assert(ml.items[0].verdict == TMT_V_KILLED && strcmp(ml.items[0].evidence, "sanitizer") == 0);
  assert(ml.items[0].witness[0] == '\0' && ml.items[0].timeout_evidence[0] == '\0');
  /* Appending reports a checkpoint it cannot write */
  char ro[700];
  snprintf(ro, sizeof(ro), "%s/missing-dir/ck.jsonl", dir);
  assert(tmt_checkpoint_append(ro, "fp1", &ml.items[0]) != 0);
  assert(tmt_checkpoint_append(ck, "fp1", &ml.items[0]) == 0);
  strcpy(ml.items[0].sanitizer_detail, "test exit=1: second failure");
  assert(tmt_checkpoint_append(ck, "fp1", &ml.items[0]) == 0);
  ml.items[0].sanitizer_detail[0] = 0;
  assert(tmt_checkpoint_load(ck, "fp1", &ml, false) == 0);
  assert(strcmp(ml.items[0].sanitizer_detail, "test exit=1: second failure") == 0);
  /* A record cut short by a failed write counts for nothing, and the next record starts on a line
     of its own: here the cut one would have made the mutant a survivor again */
  cf = fopen(ck, "w");
  assert(cf);
  fprintf(cf, "FP2\tfp1\nRES\tabc\t%u\treplayed\t-\t-\t.\nRES\tabc\t%u\treplayed\t-\t-", (unsigned)TMT_V_KILLED,
          (unsigned)TMT_V_INPUT_GAP);
  fclose(cf);
  ml.items[0].verdict = 0;
  assert(tmt_checkpoint_load(ck, "fp1", &ml, false) == 0);
  assert(ml.items[0].verdict == TMT_V_KILLED);
  /* a record without its end mark (cut before it, then ended by a later newline) neither */
  cf = fopen(ck, "a");
  assert(cf);
  fprintf(cf, "\nRES\tabc\t%u\treplayed\t-\t-\n", (unsigned)TMT_V_INPUT_GAP);
  fclose(cf);
  assert(tmt_checkpoint_load(ck, "fp1", &ml, false) == 0);
  assert(ml.items[0].verdict == TMT_V_KILLED);
  /* After a cut record, an append is read back */
  cf = fopen(ck, "a");
  assert(cf);
  fprintf(cf, "RES\tabc\t%u\trepl", (unsigned)TMT_V_INPUT_GAP);
  fclose(cf);
  tmt_mutant again = ml.items[0];
  again.verdict = TMT_V_ASSERTION_GAP;
  snprintf(again.evidence, sizeof(again.evidence), "observed");
  assert(tmt_checkpoint_append(ck, "fp1", &again) == 0);
  assert(tmt_checkpoint_load(ck, "fp1", &ml, false) == 0);
  assert(ml.items[0].verdict == TMT_V_ASSERTION_GAP && strcmp(ml.items[0].evidence, "observed") == 0);
  /* A fresh checkpoint gets its header */
  char fresh[700];
  snprintf(fresh, sizeof(fresh), "%s/fresh.ck", dir);
  assert(tmt_checkpoint_append(fresh, "fp2", &again) == 0);
  size_t flen = 0;
  char *fbody = tmt_read_file(fresh, &flen);
  assert(fbody && strncmp(fbody, "FP2\tfp2\nRES\tabc\t", 14) == 0 && fbody[flen - 1] == '\n');
  assert(strstr(fbody, "\t.\n") == fbody + flen - 3);
  free(fbody);
  /* A header cut short is written again, and the records after it count */
  for (int cut = 0; cut < 3; cut++) {
    static const char *const heads[] = {"FP", "FP2\t", "FP2\tfp"};
    cf = fopen(fresh, "w");
    assert(cf);
    fputs(heads[cut], cf);
    fclose(cf);
    assert(tmt_checkpoint_append(fresh, "fp2", &again) == 0);
    ml.items[0].verdict = 0;
    assert(tmt_checkpoint_load(fresh, "fp2", &ml, false) == 0);
    assert(ml.items[0].verdict == TMT_V_ASSERTION_GAP);
  }
  /* ... also when the run loads the checkpoint before it appends: a cut header is no mismatch */
  for (int cut = 0; cut < 3; cut++) {
    static const char *const heads[] = {"FP2\t", "FP2\tf", "FP"};
    cf = fopen(fresh, "w");
    assert(cf);
    fputs(heads[cut], cf);
    fclose(cf);
    ml.items[0].verdict = 0;
    assert(tmt_checkpoint_load(fresh, "fp2", &ml, false) == 0 && ml.items[0].verdict == 0);
    assert(tmt_checkpoint_append(fresh, "fp2", &again) == 0);
    assert(tmt_checkpoint_load(fresh, "fp2", &ml, false) == 0 && ml.items[0].verdict == TMT_V_ASSERTION_GAP);
  }
  /* A record cut right after its mark counts, before and after the next append */
  cf = fopen(fresh, "w");
  assert(cf);
  fprintf(cf, "FP2\tfp2\nRES\tabc\t%u\treplayed\t-\t-\t.", (unsigned)TMT_V_KILLED);
  fclose(cf);
  ml.items[0].verdict = 0;
  assert(tmt_checkpoint_load(fresh, "fp2", &ml, false) == 0 && ml.items[0].verdict == TMT_V_KILLED);
  tmt_mutant other = again;
  snprintf(other.id, sizeof(other.id), "def");
  assert(tmt_checkpoint_append(fresh, "fp2", &other) == 0);
  ml.items[0].verdict = 0;
  assert(tmt_checkpoint_load(fresh, "fp2", &ml, false) == 0 && ml.items[0].verdict == TMT_V_KILLED);
  /* A checkpoint of the earlier format (FP, records without the mark) is a mismatch: its records
     are not loaded, it is not rewritten, and no record is appended to it */
  static const char legacy[] = "FP\tfp2\nRES\tabc\t3\tobserved\tadd input x == 5\tdiverged\n";
  cf = fopen(fresh, "w");
  assert(cf);
  fputs(legacy, cf);
  fclose(cf);
  ml.items[0].verdict = 0;
  assert(tmt_checkpoint_load(fresh, "fp2", &ml, false) == -1 && ml.items[0].verdict == 0);
  assert(tmt_checkpoint_append(fresh, "fp2", &again) != 0);
  size_t ulen = 0;
  char *ubody = tmt_read_file(fresh, &ulen);
  assert(ubody && strcmp(ubody, legacy) == 0);
  free(ubody);
  assert(tmt_checkpoint_load(fresh, "fp2", &ml, true) == 0 && file_size(fresh) == 0);
  /* Neither is a header of another fingerprint that only shares a prefix with this one */
  cf = fopen(fresh, "w");
  assert(cf);
  fprintf(cf, "FP2\tfp22\nRES\tabc\t%u\treplayed\t-\t-\t.\n", (unsigned)TMT_V_KILLED);
  fclose(cf);
  assert(tmt_checkpoint_load(fresh, "fp2", &ml, false) == -1 && ml.items[0].verdict == 0);
  /* ... nor a file where another run's header follows this run's records */
  cf = fopen(fresh, "w");
  assert(cf);
  fprintf(cf, "FP2\tfp2\nRES\tabc\t%u\treplayed\t-\t-\t.\nFP2\toth\nRES\tabc\t%u\treplayed\t-\t-\t.\n",
          (unsigned)TMT_V_SOURCE_SURVIVOR, (unsigned)TMT_V_KILLED);
  fclose(cf);
  assert(tmt_checkpoint_load(fresh, "fp2", &ml, false) == -1);
  /* ... and reset drops it before any of its records is applied */
  ml.items[0].verdict = 0;
  ml.items[0].evidence[0] = '\0';
  assert(tmt_checkpoint_load(fresh, "fp2", &ml, true) == 0 && file_size(fresh) == 0);
  assert(ml.items[0].verdict == 0 && ml.items[0].evidence[0] == '\0');
  /* A header cut short within this run's fingerprint is written again whole, and the record after
     it loads */
  cf = fopen(fresh, "w");
  assert(cf);
  fputs("FP2\tfp", cf);
  fclose(cf);
  assert(tmt_checkpoint_load(fresh, "fp2", &ml, false) == 0);
  assert(tmt_checkpoint_append(fresh, "fp2", &again) == 0);
  ml.items[0].verdict = 0;
  assert(tmt_checkpoint_load(fresh, "fp2", &ml, false) == 0 && ml.items[0].verdict == again.verdict);
  ml.items[0].verdict = 0;
  ml.items[0].evidence[0] = '\0';
  unlink(fresh);
  /* An append under another fingerprint (a run that started on the same empty file) changes nothing */
  assert(tmt_checkpoint_append(fresh, "fp2", &again) == 0);
  size_t blen = 0;
  char *before = tmt_read_file(fresh, &blen);
  assert(before);
  assert(tmt_checkpoint_append(fresh, "fp", &again) != 0);   /* a prefix of this one */
  assert(tmt_checkpoint_append(fresh, "fp22", &again) != 0); /* this one as a prefix */
  size_t alen = 0;
  char *after = tmt_read_file(fresh, &alen);
  assert(after && alen == blen && memcmp(before, after, blen) == 0);
  free(before);
  free(after);
  /* Reset empties only a checkpoint of its own: a checkpoint path that is a symlink or another name
     of a file of the user's leaves that file as it is (and the mismatch stands) */
  {
    char user_file[1200], link_path[1200], abs_dir[PATH_MAX];
    assert(realpath(argv[1], abs_dir)); /* the link must lead to the file from any directory */
    snprintf(user_file, sizeof(user_file), "%s/user-notes.txt", abs_dir);
    snprintf(link_path, sizeof(link_path), "%s/ckpt-link", abs_dir);
    for (int kind = 0; kind < 2; kind++) {
      FILE *uf = fopen(user_file, "w");
      assert(uf);
      fputs("FP2\tsomeone-else\nkeep these bytes\n", uf);
      fclose(uf);
      unlink(link_path);
      assert((kind == 0 ? symlink(user_file, link_path) : link(user_file, link_path)) == 0);
      assert(tmt_checkpoint_load(link_path, "fp2", &ml, true) == -1);
      size_t ulen = 0;
      char *ub = tmt_read_file(user_file, &ulen);
      assert(ub && strcmp(ub, "FP2\tsomeone-else\nkeep these bytes\n") == 0);
      free(ub);
    }
    unlink(link_path);
    /* Appending through a link to an empty file of the user's writes nothing there */
    for (int kind = 0; kind < 2; kind++) {
      FILE *uf = fopen(user_file, "w");
      assert(uf);
      fclose(uf);
      unlink(link_path);
      assert((kind == 0 ? symlink(user_file, link_path) : link(user_file, link_path)) == 0);
      tmt_mutant one;
      memset(&one, 0, sizeof(one));
      snprintf(one.id, sizeof(one.id), "m-link");
      one.verdict = 1;
      assert(tmt_checkpoint_append(link_path, "fp2", &one) != 0);
      assert(file_size(user_file) == 0);
    }
    unlink(link_path);
    /* Ordinary text put at the checkpoint's name (one name only) is not a checkpoint: not emptied */
    FILE *tf = fopen(link_path, "w");
    assert(tf);
    fputs("notes of the user\n", tf);
    fclose(tf);
    assert(tmt_checkpoint_load(link_path, "fp2", &ml, true) == -1);
    assert(file_size(link_path) == (long)strlen("notes of the user\n"));
    unlink(link_path);
    /* ... nor a report that only starts with "FP" */
    tf = fopen(link_path, "w");
    assert(tf);
    fputs("FPS\tframe_time_ms\n60\t16.6\n", tf);
    fclose(tf);
    assert(tmt_checkpoint_load(link_path, "fp2", &ml, true) == -1);
    assert(file_size(link_path) == (long)strlen("FPS\tframe_time_ms\n60\t16.6\n"));
    /* ... nor one line, with or without a newline, that only looks like a header: "FPS\t60",
       "FP2\t16.6 ms", "FP2\t60" (60 is not this run's fingerprint, nor as long as one) */
    static const char *const one_line[] = { "FPS\t60", "FP2\t16.6 ms", "FP2\t60", "FP2\t60\n" };
    for (int k = 0; k < 4; k++) {
      tf = fopen(link_path, "w");
      assert(tf);
      fputs(one_line[k], tf);
      fclose(tf);
      assert(tmt_checkpoint_load(link_path, "fp2", &ml, true) == -1);
      tmt_mutant rec;
      memset(&rec, 0, sizeof(rec));
      snprintf(rec.id, sizeof(rec.id), "m-one");
      rec.verdict = 1;
      assert(tmt_checkpoint_append(link_path, "fp2", &rec) != 0);
      size_t olen = 0;
      char *ob = tmt_read_file(link_path, &olen);
      assert(ob && strcmp(ob, one_line[k]) == 0);
      free(ob);
    }
    /* ... nor a summary with a header-like line and a result row that is no record */
    static const char *const summaries[] = { "FP\tfp2\nRES\tPASS\n", "FP\tfp9\nRES\tparser-smoke\t0\t18\t24\t0\n",
                                             "FP\tfp9\nRES\tabc\t0\t18\t24\t0\n", "FP\tfp9\nRES\tabc\t17\t18\t24\t0\n",
                                             "FP\tfp9\nRES\tparser-smoke\t1\t18\t24\t0\n" };
    for (int k = 0; k < 5; k++) {
      tf = fopen(link_path, "w");
      assert(tf);
      fputs(summaries[k], tf);
      fclose(tf);
      assert(tmt_checkpoint_load(link_path, "fp2", &ml, true) == -1);
      assert(file_size(link_path) == (long)strlen(summaries[k]));
    }
    /* ... while a checkpoint of the earlier format with a record of that shape is reset */
    tf = fopen(link_path, "w");
    assert(tf);
    fputs("FP\tfp9\nRES\t0123456789abcdef\t1\tobserved\t-\t-\n", tf);
    fclose(tf);
    assert(tmt_checkpoint_load(link_path, "fp2", &ml, true) == 0 && file_size(link_path) == 0);
    unlink(link_path);
    unlink(user_file);
  }
  /* A malformed final number must not wrap to a kill or leave a previous kill in force. */
  const char *invalid[] = {"+1", "-4294967295", " 1", "4294967297", "18446744073709551617", "1x", ""};
  for (size_t i = 0; i < sizeof(invalid) / sizeof(*invalid); i++) {
    cf = fopen(fresh, "w");
    assert(cf);
    fprintf(cf, "FP2\tfp2\nRES\tabc\t1\treplayed\t-\t-\t.\nRES\tabc\t%s\treplayed\t-\t-\t.\n", invalid[i]);
    assert(fclose(cf) == 0);
    ml.items[0].verdict = 0;
    assert(tmt_checkpoint_load(fresh, "fp2", &ml, false) == 0 && ml.items[0].verdict == 0);
  }
  /* The same header again (rewritten after a cut) is no mismatch */
  cf = fopen(fresh, "w");
  assert(cf);
  fprintf(cf, "FP2\tfp2\nRES\tabc\t%u\treplayed\t-\t-\t.\nFP2\tfp2\n", (unsigned)TMT_V_KILLED);
  fclose(cf);
  ml.items[0].verdict = 0;
  assert(tmt_checkpoint_load(fresh, "fp2", &ml, false) == 0 && ml.items[0].verdict == TMT_V_KILLED);
  tmt_mutant_list_free(&ml);
  /* Reverse record order, many hash collisions, unknown IDs, transient and unknown codes. */
  enum { count = 2048 };
  tmt_mutant_list many = {.items = calloc(count, sizeof(tmt_mutant)), .count = count};
  assert(many.items);
  cf = fopen(ck, "w");
  assert(cf);
  fputs("FP2\tfp1\nRES\tmissing\t1\tobserved\t-\t-\t.\n", cf);
  for (unsigned j = count; j > 0; j--) {
    tmt_mutant *m = &many.items[j-1];
    snprintf(m->id, sizeof(m->id), "%016x", j);
    fprintf(cf, "RES\t%s\t%u\tobserved\t-\t-\t.\n", m->id, j % 18);
  }
  assert(fclose(cf) == 0);
  assert(tmt_checkpoint_load(ck, "fp1", &many, false) == 0);
  for (unsigned j = 1; j <= count; j++) {
    unsigned v = j % 18;
    bool stable = (v >= 1 && v <= 8) || v == TMT_V_IGNORED || v == TMT_V_PROBED_SURVIVOR;
    assert(many.items[j-1].verdict == (stable ? v : 0));
    assert((many.items[j-1].evidence[0] != 0) == stable);
  }
  tmt_mutant_list_free(&many);
  /* A pending signal stops a hash before another read, leaving the descriptor to the caller. */
  int fd = open(ck, O_RDONLY);
  assert(fd >= 0);
  char hash[65];
  tmt_runner_install_signal_handlers();
  assert(raise(SIGINT) == 0);
  assert(tmt_sha256_file_hex(ck, hash, tmt_runner_interrupted) == -1);
  assert(tmt_sha256_fd_hex(fd, hash, tmt_runner_interrupted) == -1);
  assert(lseek(fd, 0, SEEK_CUR) == 0 && close(fd) == 0);
  printf("test_manifest: ALL PASSED\n");
  return 0;
}
