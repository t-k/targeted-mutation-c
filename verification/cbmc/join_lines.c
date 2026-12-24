/* join_lines of src/c/candidates.c, which joins the lines of C source before the scan for signal calls,
   against a second implementation in two passes, for every text of LINE_LEN bytes. Run by
   scripts/verify-cbmc.sh. */
#ifndef SOURCE_C
#define SOURCE_C "../../src/c/candidates.c"
#endif
#include SOURCE_C

#ifndef LINE_LEN
#define LINE_LEN 6
#endif

/* CBMC has no model of it */
size_t strspn(const char *text, const char *set)
{
  size_t n = 0;
  for (; text[n]; n++) {
    size_t i = 0;
    while (set[i] && set[i] != text[n]) i++;
    if (!set[i]) break;
  }
  return n;
}

static char text_bytes[LINE_LEN + 1];

void check_join_lines(void)
{
  char lines[LINE_LEN + 1], expected[LINE_LEN + 1];
  const size_t len = LINE_LEN;
  size_t n = 0, m = 0;
  __CPROVER_havoc_object(text_bytes);
  for (size_t i = 0; i < LINE_LEN; i++) __CPROVER_assume(text_bytes[i] != '\0');
  text_bytes[LINE_LEN] = '\0';
  const char *text = text_bytes;

  /* First every end of a line becomes \n, then a backslash, blanks and \n go */
  for (size_t i = 0; i < len; i++) {
    if (text[i] == '\n' && i > 0 && text[i - 1] == '\r') continue;
    lines[n++] = text[i] == '\r' ? '\n' : text[i];
  }
  for (size_t i = 0; i < n; i++) {
    size_t end = i + 1;
    while (end < n && (lines[end] == ' ' || lines[end] == '\t' || lines[end] == '\v' || lines[end] == '\f')) end++;
    if (lines[i] == '\\' && end < n && lines[end] == '\n') i = end;
    else expected[m++] = lines[i];
  }

  char *joined = join_lines(text);
  if (!joined) return; /* no memory: the caller refuses the source */
  __CPROVER_assert(strlen(joined) == m, "joined length");
  for (size_t i = 0; i < m; i++) __CPROVER_assert(joined[i] == expected[i], "joined text");
  free(joined);
}
