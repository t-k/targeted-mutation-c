/* Link manifests written by tmt-cc: the SITE2 records of 0.4.0 carry the rules a tmt:ignore
   covers, and SITE records from an older tmt-cc (a persistent --work-dir) still load.
   Includes campaign.c to reach its static reader. */
#include "../src/c/campaign.c"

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
  assert(tmt_classify_test_exit(&cfg, 0, 0) == TMT_TEST_EXIT_PASS);
  assert(tmt_classify_test_exit(&cfg, 1, 0) == TMT_TEST_EXIT_KILLED);
  assert(tmt_classify_test_exit(&cfg, 126, 0) == TMT_TEST_EXIT_KILLED);
  assert(tmt_classify_test_exit(&cfg, 127, 0) == TMT_TEST_EXIT_KILLED);
  assert(tmt_classify_test_exit(&cfg, 0, SIGSEGV) == TMT_TEST_EXIT_KILLED);

  cfg.has_test_killed_exit = true;
  cfg.test_killed_exit_mask[0] = (1ULL << 19);
  assert(tmt_classify_test_exit(&cfg, 19, 0) == TMT_TEST_EXIT_KILLED);
  assert(tmt_classify_test_exit(&cfg, 1, 0) == TMT_TEST_EXIT_ERROR);
  assert(tmt_classify_test_exit(&cfg, 127, 0) == TMT_TEST_EXIT_ERROR);
  assert(tmt_classify_test_exit(&cfg, 0, SIGTERM) == TMT_TEST_EXIT_ERROR);

  tmt_config_init_defaults(&cfg);
  cfg.has_test_error_exit = true;
  cfg.test_error_exit_mask[0] = (1ULL << 2);
  assert(tmt_classify_test_exit(&cfg, 2, 0) == TMT_TEST_EXIT_ERROR);
  assert(tmt_classify_test_exit(&cfg, 1, 0) == TMT_TEST_EXIT_KILLED);
  assert(tmt_classify_test_exit(&cfg, 0, SIGABRT) == TMT_TEST_EXIT_KILLED);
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

int main(int argc, char **argv) {
  test_slow_baseline_note_and_exit_filter();
  tmt_proc_result child;
  assert(tmt_runner_exec(NULL, "true", "/dev/null/missing", NULL, 5, 1, false, &child) != 0);
  assert(child.spawn_failed && child.failure_errno == ENOTDIR && strcmp(child.failure_step, "chdir") == 0);
  assert(tmt_runner_exec(NULL, "exit 126", ".", NULL, 5, 1, false, &child) == 0);
  assert(!child.spawn_failed && child.exit_code == 126);
  test_replay_eta();
  test_multiline_source_mutant();
  test_margin_source_form();
  assert(argc == 2);
  const char *dir = argv[1];
  test_source_mutant_key();
  test_sidecar_sites(dir);
  test_environment_fingerprint();
  test_inconclusive_runs();
  test_recheck_sample();
  test_kills_to_confirm(dir);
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
  /* The same header again (rewritten after a cut) is no mismatch */
  cf = fopen(fresh, "w");
  assert(cf);
  fprintf(cf, "FP2\tfp2\nRES\tabc\t%u\treplayed\t-\t-\t.\nFP2\tfp2\n", (unsigned)TMT_V_KILLED);
  fclose(cf);
  ml.items[0].verdict = 0;
  assert(tmt_checkpoint_load(fresh, "fp2", &ml, false) == 0 && ml.items[0].verdict == TMT_V_KILLED);
  tmt_mutant_list_free(&ml);
  printf("test_manifest: ALL PASSED\n");
  return 0;
}
