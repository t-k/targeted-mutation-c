/* The two functions of src/c/config.c that walk a line of tmt.toml around the proved kernels of
   tmt_gate_policy.h, against a second implementation written from the TOML grammar, for every line of
   LINE_LEN bytes. Run by scripts/verify-cbmc.sh for one length after the other: a length CBMC knows is
   much less work than one it has to choose. */
#ifndef SOURCE_C
#define SOURCE_C "../../src/c/config.c"
#endif
#include SOURCE_C

#ifndef LINE_LEN
#define LINE_LEN 8
#endif

/* A line whose NUL is the last byte of its array, so that a read past it is out of bounds */
static char line_bytes[LINE_LEN + 1];

/* Up to this length every byte and depth. The kernels are proved for all of them, and the scan tells no
   more bytes apart than those below: longer lines take one byte of each kind, and depths near 0 */
#define WHOLE_LEN 5

static char *any_line(void)
{
  __CPROVER_havoc_object(line_bytes);
  for (size_t i = 0; i < LINE_LEN; i++) __CPROVER_assume(line_bytes[i] != '\0');
  line_bytes[LINE_LEN] = '\0';
  return line_bytes;
}

/* ---- values of another tool's section ---- */

/* The state and the depth after a line, by what stands at each place of it */
static toml_scan expected_scan(toml_scan at, const char *line)
{
  size_t i = 0;
  while (line[i]) {
    const char c = line[i];
    size_t quotes = 0;
    if (at.state == TMT_TOML_PLAIN) {
      if (c == '#') break;
      if (c == '"' || c == '\'') {
        const bool three = line[i + 1] == c && line[i + 2] == c;
        if (c == '"') at.state = three ? TMT_TOML_ML_BASIC : TMT_TOML_BASIC;
        else at.state = three ? TMT_TOML_ML_LITERAL : TMT_TOML_LITERAL;
        i += three ? 3 : 1;
        continue;
      }
      if ((c == '[' || c == '{') && at.depth != UINT32_MAX) at.depth++;
      if ((c == ']' || c == '}') && at.depth != 0) at.depth--;
      i++;
      continue;
    }
    if (c == '\\' && line[i + 1] && (at.state == TMT_TOML_BASIC || at.state == TMT_TOML_ML_BASIC)) {
      i += 2;
      continue;
    }
    const char close = (at.state == TMT_TOML_BASIC || at.state == TMT_TOML_ML_BASIC) ? '"' : '\'';
    if (c != close) {
      i++;
      continue;
    }
    if (at.state == TMT_TOML_BASIC || at.state == TMT_TOML_LITERAL) {
      at.state = TMT_TOML_PLAIN;
      i++;
      continue;
    }
    /* One or two quotes are text; three close the string, after up to two more that are text */
    while (quotes < 5 && line[i] == close) {
      quotes++;
      i++;
    }
    if (quotes >= 3) at.state = TMT_TOML_PLAIN;
  }
  if (at.state == TMT_TOML_BASIC || at.state == TMT_TOML_LITERAL) at.state = TMT_TOML_PLAIN;
  return at;
}

void check_skip_foreign_line(void)
{
  toml_scan scan;
  __CPROVER_assume(scan.state == TMT_TOML_PLAIN || scan.state == TMT_TOML_ML_BASIC || scan.state == TMT_TOML_ML_LITERAL);
  char *line = any_line();
#if LINE_LEN > WHOLE_LEN
  __CPROVER_assume(scan.depth <= 2);
  for (size_t i = 0; i < LINE_LEN; i++)
    __CPROVER_assume(line[i] == '"' || line[i] == '\'' || line[i] == '\\' || line[i] == '#' || line[i] == '[' ||
                     line[i] == ']' || line[i] == 'a');
#endif
  const toml_scan expected = expected_scan(scan, line);
  skip_foreign_line(&scan, line);
  __CPROVER_assert(scan.state == expected.state, "scan state");
  __CPROVER_assert(scan.depth == expected.depth, "scan depth");
}

/* ---- section headers ---- */

/* The grammar of a header as one table for each rule: whether the text from place i to the end of the line
   can be derived from it, filled in from the end. Every index is a constant to CBMC */
static bool after[LINE_LEN + 2];   /* past a part: blanks, then the brackets that close, or a dot and a part */
static bool only[LINE_LEN + 2];    /* past a part: blanks, then the brackets that close */
static bool part[LINE_LEN + 2];    /* a part, after blanks */
static bool bare[LINE_LEN + 2];    /* the rest of a bare part */
static bool basic[LINE_LEN + 2];   /* the rest of "..." */
static bool literal[LINE_LEN + 2]; /* the rest of '...' */

static bool is_blank(char c)
{
  return c == ' ' || c == '\t';
}

static bool is_hex(char c)
{
  return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
}

static bool is_bare(char c)
{
  return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_' || c == '-';
}

/* A backslash stands at i: the digits it asks for, and the string goes on after them */
static bool escape(const char *line, size_t i)
{
  const char e = line[i + 1];
  if (e == 'b' || e == 't' || e == 'n' || e == 'f' || e == 'r' || e == 'e' || e == '"' || e == '\\') return basic[i + 2];
  if (e == 'x') return i + 4 <= LINE_LEN && is_hex(line[i + 2]) && is_hex(line[i + 3]) && basic[i + 4];
  if (e == 'u') {
    if (i + 6 > LINE_LEN || !is_hex(line[i + 2]) || !is_hex(line[i + 3]) || !is_hex(line[i + 4]) || !is_hex(line[i + 5])) return false;
    /* D8 to DF: a surrogate, no character */
    const bool surrogate = (line[i + 2] == 'd' || line[i + 2] == 'D') && line[i + 3] >= '8';
    return !surrogate && basic[i + 6];
  }
  return false; /* \U takes 8 digits: [a."\U00000041"] has 16 bytes, more than any line here */
}

static void derive(const char *line)
{
  const bool array = line[1] == '[';
  for (size_t i = LINE_LEN; i-- > 1;) {
    const char c = line[i];
    const bool closes = c == ']' && (array ? i + 2 == LINE_LEN && line[i + 1] == ']' : i + 1 == LINE_LEN);
    only[i] = closes || (is_blank(c) && only[i + 1]);
    after[i] = closes || (is_blank(c) && after[i + 1]) || (c == '.' && part[i + 1]);
    bare[i] = is_bare(c) ? bare[i + 1] : after[i];
    literal[i] = c == '\'' ? after[i + 1] : literal[i + 1];
    basic[i] = c == '"' ? after[i + 1] : (c == '\\' ? escape(line, i) : basic[i + 1]);
    part[i] = is_blank(c) ? part[i + 1]
                          : (is_bare(c) ? bare[i + 1] : (c == '"' ? basic[i + 1] : (c == '\'' && literal[i + 1])));
  }
}

static char low_hex(unsigned digit)
{
  return (char)(digit < 10 ? '0' + digit : 'a' + digit - 10);
}

static bool same_hex(char c, char low)
{
  return c == low || (low >= 'a' && c == low - 32);
}

/* The place past the quoted name that starts at i, each of its characters as it is or (in "...") by its
   number; 0 when another text stands there. Names are read in a line that derive() has accepted */
static size_t quoted_end(const char *line, size_t i, const char *name, size_t n)
{
  const char quote = line[i];
  if (quote != '"' && quote != '\'') return 0;
  i++;
  for (size_t k = 0; k < n; k++) {
    const char high = low_hex((unsigned char)name[k] / 16), low = low_hex((unsigned char)name[k] % 16);
    if (i < LINE_LEN && line[i] == name[k]) {
      i++;
    } else if (quote == '"' && i + 4 <= LINE_LEN && line[i] == '\\' && line[i + 1] == 'x' && same_hex(line[i + 2], high) &&
               same_hex(line[i + 3], low)) {
      i += 4;
    } else if (quote == '"' && i + 6 <= LINE_LEN && line[i] == '\\' && line[i + 1] == 'u' && line[i + 2] == '0' && line[i + 3] == '0' &&
               same_hex(line[i + 4], high) && same_hex(line[i + 5], low)) {
      i += 6;
    } else {
      return 0;
    }
  }
  return i < LINE_LEN && line[i] == quote ? i + 1 : 0;
}

/* Whether the first part is this name; *then: that nothing but the brackets follows it */
static bool first_is(const char *line, const char *name, bool *then)
{
  size_t n = 0;
  while (name[n]) n++;
  bool found = false, blank = true;
  *then = false;
  for (size_t from = 1; from + n < LINE_LEN; from++) {
    /* from the first place past the brackets that open, and the blanks after them */
    bool here = blank && !(from == 1 && line[1] == '[');
    for (size_t i = 0; i < n; i++) here = here && line[from + i] == name[i];
    if (here && !is_bare(line[from + n])) {
      found = true;
      *then = only[from + n];
    }
    const size_t end = blank && !(from == 1 && line[1] == '[') ? quoted_end(line, from, name, n) : 0;
    if (end) {
      found = true;
      *then = only[end];
    }
    blank = blank && (is_blank(line[from]) || (from == 1 && line[1] == '['));
  }
  return found;
}

static uint32_t expected_section(const char *line)
{
  const bool array = line[1] == '[';
  bool alone, any;
  derive(line);
  if (!part[array ? 2 : 1]) return TMT_SECTION_UNKNOWN;
  if (first_is(line, "c", &alone)) return !array && alone ? TMT_SECTION_OWN : TMT_SECTION_UNKNOWN;
  if (first_is(line, "rust", &any) || first_is(line, "go", &any) || first_is(line, "kotlin", &any) ||
      first_is(line, "swift", &any) || first_is(line, "python", &any) || first_is(line, "ts", &any) ||
      first_is(line, "fstar", &any)) return TMT_SECTION_FOREIGN;
  return TMT_SECTION_UNKNOWN;
}

void check_read_section(void)
{
  char *line = any_line();
  __CPROVER_assume(line[0] == '['); /* as its caller has checked */
  const uint32_t section = read_section(line);
  const uint32_t expected = expected_section(line);
  __CPROVER_assert((section == TMT_SECTION_OWN) == (expected == TMT_SECTION_OWN), "section own");
  __CPROVER_assert((section == TMT_SECTION_FOREIGN) == (expected == TMT_SECTION_FOREIGN), "section foreign");
  __CPROVER_assert((section == TMT_SECTION_UNKNOWN) == (expected == TMT_SECTION_UNKNOWN), "section unknown");
}
