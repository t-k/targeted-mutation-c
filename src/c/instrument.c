#define _POSIX_C_SOURCE 200809L

#include "tmt_internal.h"

#include <ctype.h>
#include <inttypes.h>
#include <limits.h>
#include <stdlib.h>
#include <string.h>

typedef struct span_node_s {
  const tmt_site *site;
  uint32_t assigned_id;
  int parent;
  int first_child;
  int next_sibling;
} span_node;

static int cmp_span_node(const void *a, const void *b) {
  const span_node *sa = (const span_node *)a;
  const span_node *sb = (const span_node *)b;
  if (sa->site->start_off != sb->site->start_off) {
    return sa->site->start_off < sb->site->start_off ? -1 : 1;
  }
  /* Wider (outer) span comes first */
  if (sa->site->end_off != sb->site->end_off) {
    return sa->site->end_off > sb->site->end_off ? -1 : 1;
  }
  return 0;
}

static void render_range_with_children(const char *src, uint32_t range_start, uint32_t range_end,
                                       const span_node *nodes, size_t n_nodes, int parent_idx,
                                       tmt_strbuf *out);

/* The line breaks of src[a, b), written as plain newlines: the probe drops the text between and
   around the operands, and the lines after it must keep their numbers (__LINE__, diagnostics) */
static void append_line_breaks(const char *src, uint32_t a, uint32_t b, tmt_strbuf *out) {
  for (uint32_t i = a; i < b; i++) {
    if (src[i] == '\n') sb_append(out, "\n", 1);
  }
}

static void render_probe_node(const char *src, const span_node *nodes, size_t n_nodes,
                              int idx, tmt_strbuf *out) {
  const tmt_site *s = nodes[idx].site;
  uint32_t sid = nodes[idx].assigned_id;
  /* The probe starts with a name (tmt_rt_gate_...): after a letter, digit or _ it would merge with
     it ("return(a) < b" as "returntmt_rt_gate_u32(...)") */
  if (s->start_off > 0 && (isalnum((unsigned char)src[s->start_off - 1]) || src[s->start_off - 1] == '_')) {
    sb_append(out, " ", 1);
  }

  tmt_strbuf lhs, rhs;
  sb_init(&lhs);
  sb_init(&rhs);
  append_line_breaks(src, s->start_off, s->lhs_start_off, &lhs);
  render_range_with_children(src, s->lhs_start_off, s->lhs_end_off, nodes, n_nodes, idx, &lhs);
  append_line_breaks(src, s->lhs_end_off, s->rhs_start_off, &lhs);
  render_range_with_children(src, s->rhs_start_off, s->rhs_end_off, nodes, n_nodes, idx, &rhs);
  append_line_breaks(src, s->rhs_end_off, s->end_off, &rhs);

  if (s->rule == TMT_RULE_CMP_BOUNDARY || s->rule == TMT_RULE_CMP_NEGATION) {
    switch (s->dom) {
      case TMT_DOM_I32:
        sb_appendf(out, "tmt_rt_gate_i32(%uu, (tmt_rt_i32)(%s), (tmt_rt_i32)(%s), %uu)", sid, lhs.data ? lhs.data : "", rhs.data ? rhs.data : "", s->op);
        break;
      case TMT_DOM_U32:
        sb_appendf(out, "tmt_rt_gate_u32(%uu, (tmt_rt_u32)(%s), (tmt_rt_u32)(%s), %uu)", sid, lhs.data ? lhs.data : "", rhs.data ? rhs.data : "", s->op);
        break;
      case TMT_DOM_I64:
        sb_appendf(out, "tmt_rt_gate_i64(%uu, (tmt_rt_i64)(%s), (tmt_rt_i64)(%s), %uu)", sid, lhs.data ? lhs.data : "", rhs.data ? rhs.data : "", s->op);
        break;
      case TMT_DOM_U64:
        sb_appendf(out, "tmt_rt_gate_u64(%uu, (tmt_rt_u64)(%s), (tmt_rt_u64)(%s), %uu)", sid, lhs.data ? lhs.data : "", rhs.data ? rhs.data : "", s->op);
        break;
      case TMT_DOM_F64:
        sb_appendf(out, "tmt_rt_gate_f64(%uu, (double)(%s), (double)(%s), %uu)", sid, lhs.data ? lhs.data : "", rhs.data ? rhs.data : "", s->op);
        break;
      case TMT_DOM_F32:
        /* Preserve IEEE binary32 rounding (e.g. float 16777216.0f == int 16777217) before widening */
        sb_appendf(out, "tmt_rt_gate_f64(%uu, (double)(float)(%s), (double)(float)(%s), %uu)", sid, lhs.data ? lhs.data : "", rhs.data ? rhs.data : "", s->op);
        break;
      case TMT_DOM_PTR:
        sb_appendf(out, "tmt_rt_gate_ptr(%uu, (const void *)(%s), (const void *)(%s), %uu)", sid, lhs.data ? lhs.data : "", rhs.data ? rhs.data : "", s->op);
        break;
      default:
        sb_append(out, src + s->start_off, s->end_off - s->start_off);
        break;
    }
  } else if (s->rule == TMT_RULE_LOGICAL_OP) {
    const char *orig_op = (s->op == 1u) ? "&&" : "||";
    const char *flip_op = (s->op == 1u) ? "||" : "&&";
    /* Preserve exact short-circuit evaluation, evaluation count, 0/1 value, and avoid identifier shadowing.
       Each operand is written once: in a && b && c the left operand holds the inner probe, and writing
       it once per mode made the instrumented source grow as 3^(terms-1).
       Modes: 0 the original operator, 1 the flipped one, 2 !!lhs, 3 !!rhs, 4 constant 1, else 0.
       The operator that decides on the left operand alone does so when lhs differs from its
       identity (&&: 0, ||: 1), and the value is then lhs.
       Every if body is braced: the line breaks of the operands land inside them, and an unbraced body
       followed by a statement on the next line is what -Wmisleading-indentation (-Werror) reports */
    int is_and = (s->op == 1u) ? 1 : 0;
    (void)orig_op;
    (void)flip_op;
    sb_appendf(out,
      "(__extension__ ({ tmt_rt_u32 tmt_rt_m_%u_ = tmt_rt_gate_logic_mode(%uu); int tmt_rt_v_%u_ = 0; "
      "int tmt_rt_r_%u_ = 1; "
      "if (tmt_rt_m_%u_ <= 2u) { tmt_rt_v_%u_ = !!(%s); } "
      "if (tmt_rt_m_%u_ >= 4u) { tmt_rt_r_%u_ = 0; tmt_rt_v_%u_ = tmt_rt_m_%u_ == 4u; } "
      "else if (tmt_rt_m_%u_ == 2u) { tmt_rt_r_%u_ = 0; } "
      "else if (tmt_rt_m_%u_ != 3u && tmt_rt_v_%u_ != ((tmt_rt_m_%u_ == 0u) == %d)) { tmt_rt_r_%u_ = 0; } "
      "if (tmt_rt_r_%u_) { tmt_rt_v_%u_ = !!(%s); } "
      "tmt_rt_v_%u_; }))",
      sid, sid, sid,
      sid,
      sid, sid, lhs.data ? lhs.data : "",
      sid, sid, sid, sid,
      sid, sid,
      sid, sid, sid, is_and, sid,
      sid, sid, rhs.data ? rhs.data : "",
      sid);
  } else {
    sb_append(out, src + s->start_off, s->end_off - s->start_off);
  }

  sb_free(&lhs);
  sb_free(&rhs);
}

static void render_range_with_children(const char *src, uint32_t range_start, uint32_t range_end,
                                       const span_node *nodes, size_t n_nodes, int parent_idx,
                                       tmt_strbuf *out) {
  uint32_t cursor = range_start;
  int child = (parent_idx >= 0) ? nodes[parent_idx].first_child : -1;
  while (child >= 0) {
    uint32_t cs = nodes[child].site->start_off;
    uint32_t ce = nodes[child].site->end_off;
    if (cs >= cursor && ce <= range_end) {
      if (cs > cursor) sb_append(out, src + cursor, cs - cursor);
      render_probe_node(src, nodes, n_nodes, child, out);
      cursor = ce;
    }
    child = nodes[child].next_sibling;
  }
  if (range_end > cursor) {
    sb_append(out, src + cursor, range_end - cursor);
  }
}

/*
 * Instrument eligible probe sites using AST bottom-up composition and
 * Pulse-verified TmtCPatch_apply_spans for top-level disjoint spans.
 */
int tmt_instrument_source(const char *src, size_t src_len,
                          const tmt_site_list *sites, uint32_t base_site_id,
                          uint64_t build_id, char **out_src, size_t *out_len) {
  span_node *nodes = NULL;
  size_t n_nodes = 0;
  if (sites->count > 0) {
    nodes = (span_node *)calloc(sites->count, sizeof(span_node));
    if (!nodes) return -1;
    for (size_t i = 0; i < sites->count; i++) {
      if (!sites->items[i].probe_eligible) continue;
      if (sites->items[i].ignored) continue;
      nodes[n_nodes].site = &sites->items[i];
      nodes[n_nodes].assigned_id = sites->items[i].site_id; /* assign_site_ids in tmt_cc.c */
      nodes[n_nodes].parent = -1;
      nodes[n_nodes].first_child = -1;
      nodes[n_nodes].next_sibling = -1;
      n_nodes++;
    }
  }

  if (n_nodes > 1) {
    qsort(nodes, n_nodes, sizeof(span_node), cmp_span_node);
  }

  /* Build nesting tree in O(N) using a monotonic containment stack */
  int *stack = (int *)malloc((n_nodes + 1) * sizeof(int));
  int *last_child = (int *)malloc((n_nodes + 1) * sizeof(int));
  if (!stack || !last_child) {
    free(stack); free(last_child); free(nodes);
    return -1;
  }
  for (size_t i = 0; i < n_nodes; i++) last_child[i] = -1;
  size_t sp = 0;
  for (size_t i = 0; i < n_nodes; i++) {
    while (sp > 0 && nodes[stack[sp - 1]].site->end_off < nodes[i].site->end_off) {
      sp--;
    }
    int p = (sp > 0) ? stack[sp - 1] : -1;
    nodes[i].parent = p;
    if (p >= 0) {
      if (nodes[p].first_child < 0) nodes[p].first_child = (int)i;
      else nodes[last_child[p]].next_sibling = (int)i;
      last_child[p] = (int)i;
    }
    stack[sp++] = (int)i;
  }
  free(stack);
  free(last_child);

  /* Collect top-level disjoint spans for Pulse-verified TmtCPatch */
  uint32_t *starts = (uint32_t *)calloc(n_nodes + 1, sizeof(uint32_t));
  uint32_t *ends = (uint32_t *)calloc(n_nodes + 1, sizeof(uint32_t));
  uint32_t *roffs = (uint32_t *)calloc(n_nodes + 1, sizeof(uint32_t));
  uint32_t *rlens = (uint32_t *)calloc(n_nodes + 1, sizeof(uint32_t));
  tmt_strbuf repl_buf;
  sb_init(&repl_buf);
  uint32_t n_top = 0;
  uint32_t last_end = 0;

  for (size_t i = 0; i < n_nodes; i++) {
    if (nodes[i].parent != -1) continue;
    if (nodes[i].site->start_off < last_end) continue; /* skip partial overlap */
    tmt_strbuf rendered;
    sb_init(&rendered);
    render_probe_node(src, nodes, n_nodes, (int)i, &rendered);
    starts[n_top] = nodes[i].site->start_off;
    ends[n_top] = nodes[i].site->end_off;
    roffs[n_top] = (uint32_t)repl_buf.len;
    rlens[n_top] = (uint32_t)rendered.len;
    sb_append(&repl_buf, rendered.data ? rendered.data : "", rendered.len);
    sb_free(&rendered);
    last_end = nodes[i].site->end_off;
    n_top++;
  }

  uint32_t out_cap = (uint32_t)(src_len + repl_buf.len + 1024);
  uint32_t needed = TmtCPatch_validate_and_measure_spans(
    (uint32_t)src_len, (uint32_t)repl_buf.len, n_top, starts, ends, roffs, rlens, out_cap);
  if (needed == TmtCPatch_patch_invalid) {
    free(nodes); free(starts); free(ends); free(roffs); free(rlens); sb_free(&repl_buf);
    return -1;
  }

  uint8_t *patched = (uint8_t *)malloc((size_t)needed + 1);
  if (!patched) {
    free(nodes); free(starts); free(ends); free(roffs); free(rlens); sb_free(&repl_buf);
    return -1;
  }
  uint32_t written = TmtCPatch_apply_spans(
    (uint8_t *)src, (uint32_t)src_len,
    (uint8_t *)(repl_buf.data ? repl_buf.data : ""), (uint32_t)repl_buf.len,
    n_top, starts, ends, roffs, rlens, patched, needed);

  free(nodes); free(starts); free(ends); free(roffs); free(rlens); sb_free(&repl_buf);
  if (written == TmtCPatch_patch_invalid) {
    free(patched);
    return -1;
  }

  tmt_strbuf final_src;
  sb_init(&final_src);
  /* The runtime header then includes no system header (see tmt_c_rt.h) */
  sb_append_str(&final_src, "#define TMT_RT_INSTRUMENTED_TU 1\n#include \"tmt_c_rt.h\"\n#undef TMT_RT_INSTRUMENTED_TU\n");
  if (sites->count > 0 && sites->items[0].file[0]) {
    sb_appendf(&final_src, "#line 1 \"%s\"\n", sites->items[0].file);
  } else {
    sb_append_str(&final_src, "#line 1\n");
  }
  sb_append(&final_src, (const char *)patched, written);
  free(patched);

  sb_appendf(&final_src,
    /* The marker tmt-cc looks for in a link's output (holds_instrumented_code in tmt_cc.c),
       kept by the constructor's read of it; written as two literals so that tmtc's own binary,
       which holds this text, does not carry it. The TU's first site id follows it, so a link's
       output tells which archive members it took */
    "\nstatic const char tmt_rt_tu_mark_%016" PRIx64 "[] = \"tmt-c-\" \"instrumented-tu:%08x\";\n"
    "__attribute__((constructor)) static void tmt_rt_tu_reg_%016" PRIx64 "(void) { "
    "(void)*(volatile const char *)tmt_rt_tu_mark_%016" PRIx64 "; "
    "tmt_rt_register_build((tmt_rt_u64)0x%016" PRIx64 "ULL, %uu); }\n",
    build_id, base_site_id, build_id, build_id, build_id, (uint32_t)sites->count);

  *out_src = final_src.data;
  *out_len = final_src.len;
  return 0;
}

/* Line breaks and tabs read as spaces (the scan record carries the expression on one line) */
static char flat_char(char c) {
  return c == '\n' || c == '\r' || c == '\t' ? ' ' : c;
}

/* Skips a string or character literal, or a block comment, starting at text[k] (within n bytes):
   returns the index just after it, or k when none starts there */
/* The length of a line splice at text[j]: a backslash, any spaces or tabs (compilers allow them),
   then LF or CR LF; 0 when there is none */
static size_t splice_len(const char *text, size_t j, size_t n) {
  if (j >= n || text[j] != '\\') return 0;
  size_t q = j + 1;
  while (q < n && (text[q] == ' ' || text[q] == '\t' || text[q] == '\f' || text[q] == '\v')) q++;
  if (q < n && text[q] == '\n') return q + 1 - j;
  if (q + 1 < n && text[q] == '\r' && text[q + 1] == '\n') return q + 2 - j;
  return 0;
}

static size_t skip_literal(const char *text, size_t k, size_t n) {
  char c = text[k];
  if (c == '\'' && k > 0) {
    /* A C23 digit separator (1'000, 0xffff'ffff) is no quote: the number it is in starts with a
       digit */
    size_t b = k;
    while (b > 0 && (isalnum((unsigned char)text[b - 1]) || text[b - 1] == '_' || text[b - 1] == '\'' ||
                     text[b - 1] == '.')) {
      b--;
    }
    if (b < k && isdigit((unsigned char)text[b])) return k;
  }
  if (c == '"' || c == '\'') {
    size_t j = k + 1;
    while (j < n && text[j] != c && text[j] != '\n') {
      /* A line splice is taken out before anything else is read, also after the backslash of an
         escape ("a\\<line break>n" is "a\n") */
      size_t sl = splice_len(text, j, n);
      if (sl) {
        j += sl;
        continue;
      }
      if (text[j] != '\\') {
        j++;
        continue;
      }
      j++; /* an escape: the next character after any splices */
      while ((sl = splice_len(text, j, n)) != 0) j += sl;
      if (j < n) j++;
    }
    return j < n ? j + 1 : n;
  }
  if (c == '/' && k + 1 < n && text[k + 1] == '*') {
    for (size_t j = k + 2; j + 1 < n; j++) {
      if (text[j] == '*' && text[j + 1] == '/') return j + 2;
    }
    return n;
  }
  return k;
}

/* A line splice outside literals in the source span (a backslash, spaces, then the line break)
   reaches the part as a backslash and spaces: written so, the backslash stands alone in the code.
   Each backslash of part outside literals gets back the bytes of a splice of src[s0, s1) whose
   flattened bytes it has (the first unused one; the replacement adds no backslash, and two splices
   with one flattened form have one set of bytes up to which spaces were the line break, which the
   source decides). Returns a malloc'd copy with the splices restored, or NULL when a backslash has
   no splice to come from (the rewrite is refused) or out of memory. */
static char *restore_splices(const char *src, size_t s0, size_t s1, const char *part, size_t plen, size_t *out_len) {
  enum { CAP = 64 };
  size_t at[CAP], len[CAP];
  bool used[CAP];
  size_t n = 0;
  /* the span's line comments (up to their line break): a backslash in one is no splice */
  size_t cat[CAP], clen[CAP];
  bool cused[CAP];
  size_t nc = 0;
  for (size_t k = s0; k < s1;) {
    size_t e = skip_literal(src, k, s1);
    if (e > k) {
      k = e;
      continue;
    }
    size_t sl = splice_len(src, k, s1);
    if (sl) {
      if (n == CAP) return NULL;
      at[n] = k;
      len[n] = sl;
      used[n] = false;
      n++;
      k += sl;
      continue;
    }
    if (src[k] == '/' && k + 1 < s1 && src[k + 1] == '/') {
      size_t c0 = k;
      while (k < s1 && src[k] != '\n') k++;
      if (nc == CAP) return NULL;
      cat[nc] = c0;
      clen[nc] = k - c0;
      cused[nc] = false;
      nc++;
      continue;
    }
    k++;
  }
  char *out = (char *)malloc(plen + 1);
  if (!out) return NULL;
  memcpy(out, part, plen);
  out[plen] = '\0';
  for (size_t j = 0; j < plen;) {
    size_t e = skip_literal(out, j, plen);
    if (e > j) {
      j = e;
      continue;
    }
    if (out[j] == '/' && j + 1 < plen && out[j + 1] == '/') {
      /* one of the span's line comments, read on one line: passed over whole */
      size_t cpick = nc;
      for (size_t i = 0; i < nc && cpick == nc; i++) {
        if (cused[i] || j + clen[i] > plen) continue;
        bool same = true;
        for (size_t q = 0; q < clen[i] && same; q++) same = flat_char(src[cat[i] + q]) == flat_char(out[j + q]);
        if (same) cpick = i;
      }
      if (cpick < nc) {
        cused[cpick] = true;
        j += clen[cpick];
      } else {
        j += 2;
      }
      continue;
    }
    if (out[j] != '\\') {
      j++;
      continue;
    }
    size_t pick = n;
    for (size_t i = 0; i < n && pick == n; i++) {
      if (used[i] || j + len[i] > plen) continue;
      bool same = true;
      for (size_t q = 0; q < len[i] && same; q++) same = flat_char(src[at[i] + q]) == flat_char(out[j + q]);
      if (same) pick = i;
    }
    if (pick == n) {
      /* not one of the source's splices: a backslash of a comment (// C:\src), kept as it is */
      j++;
      continue;
    }
    used[pick] = true;
    memcpy(out + j, src + at[pick], len[pick]);
    j += len[pick];
  }
  *out_len = plen;
  return out;
}

/* The part a source mutant writes comes from the expression read on one line, with its tabs and
   line breaks as spaces. So a line comment the expression had would run on over the code after it
   ("!!((a // why + b))"), and a tab in a literal would become a space ('\t' typed as a tab byte).
   Each "//" of part outside literals and block comments that starts the text of a line comment of
   the source span src[s0, s1) is written as a block comment ("* /" for a "*" "/" in it), and each
   literal of part that is one of the span's literals holding a tab or carriage return gets that
   literal's bytes back. Returns a malloc'd copy of part with room for extra bytes after it, or
   NULL when out of memory. */
static char *block_line_comments(const char *src, size_t s0, size_t s1, const char *part, size_t plen,
                                 size_t extra, size_t *out_len) {
  /* The line comments of the span (offsets in src, lengths up to their line break) and its string
     and character literals. A text of part that could be more than one of them, with other bytes
     each (a comment that starts another, ' ' and a tab literal), cannot be told apart: NULL then,
     and the mutant is not rebuilt rather than rebuilt wrong */
  enum { CAP = 64 };
  size_t starts[CAP], lens[CAP], nc = 0;
  size_t lit_starts[CAP], lit_lens[CAP], nl = 0;
  for (size_t k = s0; k + 1 < s1;) {
    size_t j = skip_literal(src, k, s1);
    if (j != k) {
      if (src[k] == '"' || src[k] == '\'') {
        if (nl == CAP) return NULL;
        lit_starts[nl] = k;
        lit_lens[nl++] = j - k;
      }
      k = j;
      continue;
    }
    if (src[k] == '/' && src[k + 1] == '/') {
      if (nc == CAP) return NULL;
      size_t e = k;
      while (e < s1 && src[e] != '\n' && src[e] != '\r') e++;
      /* A backslash at its end (spaces after it too, as compilers take it) carries the comment
         onto the next line: not rewritten */
      size_t b = e;
      while (b > k && (src[b - 1] == ' ' || src[b - 1] == '\t' || src[b - 1] == '\f' || src[b - 1] == '\v')) b--;
      if (b > k && src[b - 1] == '\\') return NULL;
      starts[nc] = k;
      lens[nc++] = e - k;
      k = e;
      continue;
    }
    k++;
  }
  /* Each comment grows by at most 2 bytes and 1 per "*" "/" or "/" "*" in it */
  size_t cap = plen * 2 + 4 * nc + extra + 1;
  char *out = (char *)malloc(cap);
  if (!out) return NULL;
  size_t len = 0;
  for (size_t k = 0; k < plen;) {
    size_t j = skip_literal(part, k, plen);
    if (j != k) {
      const char *from = part + k;
      if (part[k] == '"' || part[k] == '\'') {
        const char *found = NULL;
        for (size_t c = 0; c < nl; c++) {
          bool same = lit_lens[c] == j - k;
          for (size_t q = 0; same && q < j - k; q++) same = flat_char(part[k + q]) == flat_char(src[lit_starts[c] + q]);
          if (!same) continue;
          if (found && memcmp(found, src + lit_starts[c], j - k) != 0) {
            free(out);
            return NULL;
          }
          found = src + lit_starts[c];
          /* A literal spliced over lines (backslash, line break): its line breaks would be
             counted twice */
          if (memchr(found, '\n', j - k) || memchr(found, '\r', j - k)) {
            free(out);
            return NULL;
          }
        }
        if (found) from = found;
      }
      memcpy(out + len, from, j - k);
      len += j - k;
      k = j;
      continue;
    }
    size_t best = 0;
    if (part[k] == '/' && k + 1 < plen && part[k + 1] == '/') {
      for (size_t c = 0; c < nc; c++) {
        /* The recorded text has its tabs as spaces */
        bool same = k + lens[c] <= plen;
        for (size_t q = 0; same && q < lens[c]; q++) same = flat_char(part[k + q]) == flat_char(src[starts[c] + q]);
        if (!same) continue;
        if (best != 0 && best != lens[c]) {
          free(out);
          return NULL;
        }
        best = lens[c];
      }
    }
    if (best == 0) {
      out[len++] = part[k++];
      continue;
    }
    out[len++] = '/';
    out[len++] = '*';
    for (size_t q = k + 2; q < k + best; q++) {
      out[len++] = part[q];
      /* "*" "/" would end the block early, "/" "*" draws -Wcomment: both split */
      if ((part[q] == '*' || part[q] == '/') && q + 1 < k + best && part[q + 1] == (part[q] == '*' ? '/' : '*')) out[len++] = ' ';
    }
    out[len++] = '*';
    out[len++] = '/';
    k += best;
  }
  *out_len = len;
  return out;
}

bool tmt_mutant_texts_whole(const tmt_mutant *m) {
  return strnlen(m->original, sizeof(m->original)) < sizeof(m->original) - 1 &&
         strnlen(m->replacement, sizeof(m->replacement)) < sizeof(m->replacement) - 1;
}

int tmt_apply_single_source_mutant(const char *src, size_t src_len,
                                   const tmt_mutant *m, char **out_src, size_t *out_len) {
  uint32_t starts[1] = { m->start_off };
  uint32_t ends[1] = { m->end_off };
  uint32_t roffs[1] = { 0 };
  uint32_t rlens[1] = { (uint32_t)strlen(m->replacement) };
  const char *repl = m->replacement;
  /* When the source span is the recorded expression (line breaks aside), write only the part
     where the replacement differs from it: line breaks and comments in the expression stay, so
     "x < // why\n 10" becomes "x <= // why\n 10", not a "10" inside the comment */
  size_t olen = strlen(m->original);
  /* A text that fills its record may have been cut off there (an expression longer than the record,
     or a replacement that did not fit): what it would write is not known, so the rewrite is refused */
  if (!tmt_mutant_texts_whole(m)) return -1;
  size_t span = m->end_off >= m->start_off && m->end_off <= src_len ? (size_t)(m->end_off - m->start_off) : 0;
  bool same = span > 0 && span == olen;
  for (size_t i = 0; same && i < olen; i++) same = flat_char(src[m->start_off + i]) == flat_char(m->original[i]);
  /* A recorded text that is not the source's (the record drops what a terminal would misread, such
     as a bidirectional control in a string): a rewrite from it would change that text too */
  if (!same) return -1;
  {
    size_t rlen = rlens[0];
    size_t pre = 0;
    while (pre < olen && pre < rlen && flat_char(m->original[pre]) == flat_char(repl[pre])) pre++;
    size_t post = 0;
    while (post < olen - pre && post < rlen - pre &&
           flat_char(m->original[olen - 1 - post]) == flat_char(repl[rlen - 1 - post])) {
      post++;
    }
    starts[0] = m->start_off + (uint32_t)pre;
    ends[0] = m->end_off - (uint32_t)post;
    repl += pre;
    rlens[0] = (uint32_t)(rlen - pre - post);
  }
  /* The line breaks the written part replaces are put back after it: the code after the expression
     keeps its line numbers (__LINE__, assert messages, debug info) */
  char *with_breaks = NULL;
  char *spliced = NULL;
  if (starts[0] <= ends[0] && ends[0] <= src_len) {
    size_t lost = 0;
    bool flattened = false; /* the span has bytes the record holds as spaces */
    for (uint32_t k = starts[0]; k < ends[0]; k++) {
      lost += src[k] == '\n';
      flattened |= src[k] == '\n' || src[k] == '\r' || src[k] == '\t';
    }
    if (flattened) {
      size_t slen = 0;
      spliced = restore_splices(src, starts[0], ends[0], repl, rlens[0], &slen);
      if (!spliced) return -1;
      repl = spliced;
      rlens[0] = (uint32_t)slen;
    }
    for (uint32_t k = 0; k < rlens[0]; k++) lost -= lost > 0 && repl[k] == '\n';
    if (flattened) {
      /* Written on the first line of the span, a __LINE__ or __builtin_LINE() in it would read
         another line */
      for (uint32_t k = 0; k + 8 <= rlens[0]; k++) {
        if (memcmp(repl + k, "__LINE__", 8) == 0 ||
            (k + 14 <= rlens[0] && memcmp(repl + k, "__builtin_LINE", 14) == 0)) {
          free(spliced);
          return -1;
        }
      }
      size_t wlen = 0;
      with_breaks = block_line_comments(src, starts[0], ends[0], repl, rlens[0], lost, &wlen);
      if (!with_breaks) {
        free(spliced);
        return -1;
      }
      memset(with_breaks + wlen, '\n', lost);
      with_breaks[wlen + lost] = '\0';
      repl = with_breaks;
      rlens[0] = (uint32_t)(wlen + lost);
    }
  }
  /* A written part that starts or ends with a letter, digit or _ next to one in the source would
     merge with it into one token ("return(a) < b" as "return__extension__ ..."), as would operator
     characters ("-++i" with -- for ++ as "---i"): a space keeps them apart (the edges of the
     expression are token boundaries) */
  char *spaced = NULL;
  if (rlens[0] > 0 && starts[0] <= ends[0] && ends[0] <= src_len) {
#define TMT_IDENT_CH(c) (isalnum((unsigned char)(c)) || (c) == '_')
#define TMT_PUNCT_CH(c) ((c) != '\0' && strchr("+-*/%&|^<>=!~.:#?", (c)) != NULL)
    /* only at the edges of the expression: inside it the neighbour is part of the original text
       ("18" written as "17" writes "7" after the "1") */
    bool lead = starts[0] == m->start_off && starts[0] > 0 &&
                ((TMT_IDENT_CH(src[starts[0] - 1]) && TMT_IDENT_CH(repl[0])) ||
                 (TMT_PUNCT_CH(src[starts[0] - 1]) && TMT_PUNCT_CH(repl[0])));
    bool trail = ends[0] == m->end_off && ends[0] < src_len &&
                 ((TMT_IDENT_CH(src[ends[0]]) && TMT_IDENT_CH(repl[rlens[0] - 1])) ||
                  (TMT_PUNCT_CH(src[ends[0]]) && TMT_PUNCT_CH(repl[rlens[0] - 1])));
#undef TMT_IDENT_CH
#undef TMT_PUNCT_CH
    if (lead || trail) {
      spaced = (char *)malloc((size_t)rlens[0] + 3);
      if (!spaced) {
        free(with_breaks);
        free(spliced);
        return -1;
      }
      size_t w = 0;
      if (lead) spaced[w++] = ' ';
      memcpy(spaced + w, repl, rlens[0]);
      w += rlens[0];
      if (trail) spaced[w++] = ' ';
      spaced[w] = '\0';
      repl = spaced;
      rlens[0] = (uint32_t)w;
    }
  }
  uint32_t cap = (uint32_t)(src_len + rlens[0] + 64);

  uint32_t needed = TmtCPatch_validate_and_measure_spans(
    (uint32_t)src_len, rlens[0], 1, starts, ends, roffs, rlens, cap);
  uint8_t *dst = needed == TmtCPatch_patch_invalid ? NULL : (uint8_t *)malloc((size_t)needed + 1);
  if (!dst) {
    free(with_breaks);
    free(spliced);
    free(spaced);
    return -1;
  }
  uint32_t written = TmtCPatch_apply_spans(
    (uint8_t *)src, (uint32_t)src_len,
    (uint8_t *)repl, rlens[0],
    1, starts, ends, roffs, rlens, dst, needed);
  free(with_breaks);
  free(spliced);
  free(spaced);
  if (written == TmtCPatch_patch_invalid) {
    free(dst);
    return -1;
  }
  dst[written] = '\0';
  *out_src = (char *)dst;
  *out_len = written;
  return 0;
}

static void push_mutant(tmt_mutant_list *out, const tmt_site *s, uint64_t build_id,
                        uint32_t rule, uint32_t mut_op, uint64_t param_u64,
                        const char *repl, const char *desc, bool probe_ok) {
  tmt_mutant m;
  memset(&m, 0, sizeof(m));
  m.build_id = build_id;
  m.site_id = s->site_id;
  m.format_min = s->format_min;
  m.format_max = s->format_max;
  m.rule = rule;
  m.dom = s->dom;
  m.orig_op = s->op;
  m.mut_op_or_mode = mut_op;
  m.is_unsigned = s->is_unsigned;
  m.probe_eligible = probe_ok ? 1 : 0;
  m.uses_source_replay = probe_ok ? 0 : 1;
  m.param_u64 = param_u64;
  m.line = s->line;
  m.col = s->col;
  m.start_off = s->start_off;
  m.end_off = s->end_off;
  snprintf(m.file, sizeof(m.file), "%s", s->file);
  snprintf(m.enclosing_fn, sizeof(m.enclosing_fn), "%s", s->enclosing_fn);
  snprintf(m.original, sizeof(m.original), "%s", s->expr_text);
  snprintf(m.replacement, sizeof(m.replacement), "%s", repl);
  snprintf(m.description, sizeof(m.description), "%s", desc);
  char reason[128];
  if (s->ignored || (s->ignore_spec[0] && tmt_ignore_spec_match(s->ignore_spec, rule, s->col, repl, reason))) {
    m.verdict = TMT_V_IGNORED;
    m.suppressed = 1;
    snprintf(m.evidence, sizeof(m.evidence), "static");
    snprintf(m.detail, sizeof(m.detail), "%s", s->ignored ? s->ignore_reason : reason);
  } else if (s->ignore_spec[0]) {
    m.ignore_unmatched = 1;
  }
  tmt_compute_mutant_id(m.file, m.enclosing_fn, m.original, s->occurrence,
                        tmt_rule_name(rule), m.replacement, m.id);
  tmt_mutant_list_push(out, &m);
}

static void replace_op_in_expr(const tmt_site *s, const char *new_op, char *out, size_t cap) {
  size_t olen = strlen(s->expr_text);
  if (s->op_start_off >= s->start_off && s->op_end_off <= s->end_off &&
      s->op_end_off - s->start_off <= olen) {
    size_t pre = s->op_start_off - s->start_off;
    size_t post = s->op_end_off - s->start_off;
    snprintf(out, cap, "%.*s%s%s", (int)pre, s->expr_text, new_op, s->expr_text + post);
  } else {
    snprintf(out, cap, "%s", new_op);
  }
}

int tmt_margin_source_form(const tmt_mutant *m, char *out, size_t cap) {
  if (m->rule != TMT_RULE_CMP_MARGIN || m->dom < TMT_DOM_I32 || m->dom > TMT_DOM_U64 ||
      m->orig_op < TMT_OP_LT || m->orig_op > TMT_OP_GE || (m->mut_op_or_mode != 1u && m->mut_op_or_mode != 2u)) {
    return -1;
  }
  if (!tmt_mutant_texts_whole(m)) return -1;
  const char *orig = m->original;
  size_t olen = strlen(orig);
  /* An expression a comment cuts: the form puts it on one line. (One cut at the record's length
     does not get here: its replacement, some 30 bytes longer, is cut too and loses its suffix.) */
  if (olen == 0) return -1;
  /* A comment (not a "//" in a string) would swallow what follows it on the one line */
  for (size_t k = 0; k < olen;) {
    size_t j = skip_literal(orig, k, olen);
    if (j != k && (orig[k] == '"' || orig[k] == '\'')) {
      k = j;
      continue;
    }
    if (orig[k] == '/' && k + 1 < olen && (orig[k + 1] == '/' || orig[k + 1] == '*')) return -1;
    k++;
  }
  /* The temporaries take names reserved for the implementation, which no operand can name */
  if (strstr(orig, "__tmt_margin")) return -1;
  const char *ty = m->dom == TMT_DOM_I32 ? "int" : m->dom == TMT_DOM_U32 ? "unsigned int" :
                   m->dom == TMT_DOM_I64 ? "long long" : "unsigned long long";
  const char *one = m->dom == TMT_DOM_I32 ? "1" : m->dom == TMT_DOM_U32 ? "1U" : m->dom == TMT_DOM_I64 ? "1LL" : "1ULL";
  bool minus = m->mut_op_or_mode == 1u;
  /* The probe keeps the original result where the margin would leave the type */
  const char *limit = minus ? (m->dom == TMT_DOM_I32 ? "(-__INT_MAX__ - 1)" : m->dom == TMT_DOM_U32 ? "0U" :
                               m->dom == TMT_DOM_I64 ? "(-__LONG_LONG_MAX__ - 1LL)" : "0ULL")
                            : (m->dom == TMT_DOM_I32 ? "__INT_MAX__" : m->dom == TMT_DOM_U32 ? "~0U" :
                               m->dom == TMT_DOM_I64 ? "__LONG_LONG_MAX__" : "~0ULL");
  const char *op = m->orig_op == TMT_OP_LT ? "<" : m->orig_op == TMT_OP_LE ? "<=" : m->orig_op == TMT_OP_GT ? ">" : ">=";
  /* The replacement is "<lhs> <op>" (a prefix of the original) + " ((T)(" + <rhs> (a suffix of it) + ") ± ONE)" */
  char marker[64], suffix[32];
  snprintf(marker, sizeof(marker), " ((%s)(", ty);
  snprintf(suffix, sizeof(suffix), ") %c %s)", minus ? '-' : '+', one);
  const char *repl = m->replacement;
  size_t rlen = strlen(repl), mlen = strlen(marker), slen = strlen(suffix);
  if (rlen <= mlen + slen || strcmp(repl + rlen - slen, suffix) != 0) return -1;
  size_t body = rlen - slen;
  size_t plen = 0, rhs_len = 0;
  bool found = false;
  for (size_t p = 1; p < olen && p + mlen < body && repl[p - 1] == orig[p - 1] && !found; p++) {
    if (strncmp(repl + p, marker, mlen) != 0) continue;
    size_t rl = body - p - mlen;
    if (rl > 0 && rl <= olen - p && memcmp(repl + p + mlen, orig + olen - rl, rl) == 0) {
      plen = p;
      rhs_len = rl;
      found = true;
    }
  }
  if (!found) return -1;
  /* The prefix ends with the operator (it is cut right after it): what comes before is the left
     operand */
  size_t end = plen, oplen = strlen(op);
  if (end < oplen + 1 || strncmp(orig + end - oplen, op, oplen) != 0) return -1;
  char before = orig[end - oplen - 1];
  if (before == '<' || before == '>' || before == '=' || before == '!') return -1;
  size_t lhs_len = end - oplen;
  while (lhs_len > 0 && orig[lhs_len - 1] == ' ') lhs_len--;
  if (lhs_len == 0) return -1;
  if (m->uses_source_replay) {
    /* Each translation unit can give the operands different types. Addition has the same
       usual arithmetic conversions as comparison, and typeof does not evaluate the sum. */
    /* Capture before checking the type so even __COUNTER__ expands only once.
       Unary plus promotes bit-fields, which __auto_type cannot capture directly. */
    if (strstr(orig, "__tm_")) return -1;
    int n = snprintf(out, cap,
                     "__extension__ ({ __auto_type __tm_l=+(%.*s); __auto_type __tm_r=+(%.*s); "
                     "__typeof__(__tm_l+__tm_r) __tm_b=__tm_r,__tm_v; __tm_l %s "
                     "(__builtin_%s_overflow(__tm_b,1,&__tm_v)?__tm_b:__tm_v); })",
                     (int)lhs_len, orig, (int)rhs_len, repl + plen + mlen, op, minus ? "sub" : "add");
    return n > 0 && (size_t)n < cap && (size_t)n < sizeof(m->replacement) - 1 ? 0 : -1;
  }
  int n = snprintf(out, cap,
                   "__extension__ ({ %s __tmt_margin_l = (%.*s), __tmt_margin_r = (%.*s); __tmt_margin_r == %s ? "
                   "__tmt_margin_l %s __tmt_margin_r : __tmt_margin_l %s (%s)(__tmt_margin_r %c %s); })",
                   ty, (int)lhs_len, orig, (int)rhs_len, repl + plen + mlen, limit, op, op, ty, minus ? '-' : '+', one);
  /* the form goes into a mutant's record in its turn: one that fills it would be refused there */
  return n > 0 && (size_t)n < cap && (size_t)n < sizeof(m->replacement) - 1 ? 0 : -1;
}

/* The text of [a, b) of the site's expression (empty when it does not lie in it) */
static int site_part(const tmt_site *s, uint32_t a, uint32_t b, const char **text) {
  size_t olen = strlen(s->expr_text);
  if (a < s->start_off || b < a || b - s->start_off > olen) return -1;
  *text = s->expr_text + (a - s->start_off);
  return (int)(b - a);
}

/* The operator swapped where it is written, with a blank on a side where it touches another
   character (a+-b as a - -b, not a--b): for operators of the same precedence and associativity,
   whose operands then group as before; comments, line breaks and columns stay */
static bool swap_op_in_place(const tmt_site *s, const char *op, char *out, size_t cap) {
  size_t olen = strlen(s->expr_text);
  if (s->op_start_off < s->start_off || s->op_end_off <= s->op_start_off || s->op_end_off - s->start_off > olen) {
    return false;
  }
  size_t pre = s->op_start_off - s->start_off, post = s->op_end_off - s->start_off;
  bool lpad = pre > 0 && !isspace((unsigned char)s->expr_text[pre - 1]);
  bool rpad = post < olen && !isspace((unsigned char)s->expr_text[post]);
  int n = snprintf(out, cap, "%.*s%s%s%s%s", (int)pre, s->expr_text, lpad ? " " : "", op, rpad ? " " : "",
                   s->expr_text + post);
  return n > 0 && (size_t)n < cap;
}

/* "((L) op (R))": the operands as they are written, grouped as the original groups them */
static bool binary_form(const tmt_site *s, const char *op, char *out, size_t cap) {
  const char *l = NULL, *r = NULL;
  int ll = site_part(s, s->lhs_start_off, s->lhs_end_off, &l);
  int rl = site_part(s, s->rhs_start_off, s->rhs_end_off, &r);
  if (ll <= 0 || rl <= 0) return false;
  int n = snprintf(out, cap, "((%.*s) %s (%.*s))", ll, l, op, rl, r);
  return n > 0 && (size_t)n < cap;
}

/* The rules judged by rebuilding the source (none has a probe) */
static void expand_source_rule(const tmt_site *s, uint64_t build_id, tmt_mutant_list *out) {
  char repl[256], desc[128];
  uint32_t kind = s->op & TMT_SRC_OP_MASK;
  bool lptr = (s->op & TMT_SRC_LHS_PTR) != 0, rptr = (s->op & TMT_SRC_RHS_PTR) != 0, fl = (s->op & TMT_SRC_FLOAT) != 0;
  if (s->rule == TMT_RULE_ARITH_OP) {
    /* + and - swap (a pointer on the right of + or of -, or two pointers, cannot), * and / swap,
       % becomes *; + and - also lose the right operand (len + 1 -> len) */
    const char *to = NULL;
    const char *from = kind == TMT_SRC_ADD ? "+" : kind == TMT_SRC_SUB ? "-" :
                       kind == TMT_SRC_MUL ? "*" : kind == TMT_SRC_DIV ? "/" : "%";
    if (kind == TMT_SRC_ADD && !rptr) to = "-";
    else if (kind == TMT_SRC_SUB && !rptr) to = "+";
    else if (kind == TMT_SRC_MUL) to = "/";
    else if (kind == TMT_SRC_DIV) to = "*";
    else if (kind == TMT_SRC_REM && !fl) to = "*";
    if (to && swap_op_in_place(s, to, repl, sizeof(repl))) {
      snprintf(desc, sizeof(desc), "replace %s with %s", from, to);
      push_mutant(out, s, build_id, TMT_RULE_ARITH_OP, 1u, 0, repl, desc, false);
    }
    const char *l = NULL;
    int ll = site_part(s, s->lhs_start_off, s->lhs_end_off, &l);
    if ((kind == TMT_SRC_ADD || kind == TMT_SRC_SUB) && !rptr && ll > 0) {
      snprintf(repl, sizeof(repl), "(%.*s)", ll, l);
      snprintf(desc, sizeof(desc), "drop the right operand of %s", from);
      push_mutant(out, s, build_id, TMT_RULE_ARITH_OP, 2u, 0, repl, desc, false);
    }
    (void)lptr;
  } else if (s->rule == TMT_RULE_BITWISE_OP) {
    const char *to = kind == TMT_SRC_AND ? "|" : kind == TMT_SRC_OR ? "&" :
                     kind == TMT_SRC_XOR ? "|" : kind == TMT_SRC_SHL ? ">>" :
                     kind == TMT_SRC_SHR ? "<<" : NULL;
    const char *from = kind == TMT_SRC_AND ? "&" : kind == TMT_SRC_OR ? "|" :
                       kind == TMT_SRC_XOR ? "^" : kind == TMT_SRC_SHL ? "<<" : ">>";
    /* << and >> share a precedence: swapped in place; &, | and ^ do not: grouped as written */
    bool same_level = kind == TMT_SRC_SHL || kind == TMT_SRC_SHR;
    if (to && (same_level ? swap_op_in_place(s, to, repl, sizeof(repl)) : binary_form(s, to, repl, sizeof(repl)))) {
      snprintf(desc, sizeof(desc), "replace %s with %s", from, to);
      push_mutant(out, s, build_id, TMT_RULE_BITWISE_OP, 1u, 0, repl, desc, false);
    }
  } else if (s->rule == TMT_RULE_UNARY_OP) {
    /* the operator goes: -x and ~x become x, !x becomes !!x (an int still) */
    const char *x = NULL;
    int xl = site_part(s, s->lhs_start_off, s->lhs_end_off, &x);
    if (xl <= 0) return;
    if (s->op == 3u) snprintf(repl, sizeof(repl), "(!!(%.*s))", xl, x);
    else snprintf(repl, sizeof(repl), "(%.*s)", xl, x);
    snprintf(desc, sizeof(desc), "drop unary %s", s->op == 1u ? "-" : s->op == 2u ? "~" : "!");
    push_mutant(out, s, build_id, TMT_RULE_UNARY_OP, s->op, 0, repl, desc, false);
  } else if (s->rule == TMT_RULE_MEMCPY_LENGTH) {
    if (strstr(s->expr_text, "__tmt_copy_len")) return;
    int n = snprintf(repl, sizeof(repl),
                     "(__extension__ ({ __typeof__(sizeof(0)) __tmt_copy_len = (%s); "
                     "__tmt_copy_len - (__tmt_copy_len != 0); }))", s->expr_text);
    if (n < 0 || (size_t)n >= sizeof(repl) - 1) return;
    push_mutant(out, s, build_id, TMT_RULE_MEMCPY_LENGTH, s->op, 0, repl,
                "shorten a nonzero memcpy length by one byte", false);
  } else if (s->rule == TMT_RULE_INC_DEC) {
    replace_op_in_expr(s, s->op == 1u ? "--" : "++", repl, sizeof(repl));
    push_mutant(out, s, build_id, TMT_RULE_INC_DEC, s->op, 0, repl,
                s->op == 1u ? "replace ++ with --" : "replace -- with ++", false);
  } else if (s->rule == TMT_RULE_COMPOUND_ASSIGN) {
    const char *to = kind == TMT_SRC_ADD ? "-=" : kind == TMT_SRC_SUB ? "+=" :
                     kind == TMT_SRC_MUL ? "/=" : kind == TMT_SRC_DIV ? "*=" :
                     kind == TMT_SRC_REM && !fl ? "*=" :
                     kind == TMT_SRC_AND ? "|=" : kind == TMT_SRC_OR ? "&=" :
                     kind == TMT_SRC_XOR ? "|=" : kind == TMT_SRC_SHL ? ">>=" :
                     kind == TMT_SRC_SHR ? "<<=" : NULL;
    if (!to || s->op_end_off <= s->op_start_off) return;
    replace_op_in_expr(s, to, repl, sizeof(repl));
    snprintf(desc, sizeof(desc), "replace %.*s with %s", (int)(s->op_end_off - s->op_start_off),
             s->expr_text + (s->op_start_off - s->start_off), to);
    push_mutant(out, s, build_id, TMT_RULE_COMPOUND_ASSIGN, 1u, 0, repl, desc, false);
  } else if (s->rule == TMT_RULE_COND_CONST) {
    /* A direct boolean argument (3 true, 4 false) has one type-preserving flip. */
    if (s->op == 3u || s->op == 4u) {
      push_mutant(out, s, build_id, TMT_RULE_COND_NEGATE, 1u, 0, s->op == 3u ? "false" : "true",
                  "flip boolean argument", false);
      return;
    }
    /* op: 1 when the condition is a nonzero constant (while (1)), 2 when it is 0: no mutant writes
       the value it has */
    if (s->op != 1u) {
      push_mutant(out, s, build_id, TMT_RULE_COND_CONST, 1u, 0, "1", "replace the condition with 1 (always true)", false);
    }
    if (s->op != 2u) {
      push_mutant(out, s, build_id, TMT_RULE_COND_CONST, 2u, 0, "0", "replace the condition with 0 (always false)", false);
    }
    if (strlen(s->expr_text) <= sizeof(repl) - 4) {
      snprintf(repl, sizeof(repl), "!(%.*s)", (int)sizeof(repl) - 4, s->expr_text);
      push_mutant(out, s, build_id, TMT_RULE_COND_NEGATE, 1u, 0, repl, "negate the condition", false);
    }
  } else if (s->rule == TMT_RULE_RETURN_VALUE) {
    /* 0 in place of the value (1 when it is already 0: 0U, (0), 0.0; a null pointer stays as it
       is). op: 1 a pointer, 2 the value is 0, 4 a stdbool.h true/false literal */
    bool zero = (s->op & 2u) != 0;
    if ((s->op & 4u) != 0) {
      push_mutant(out, s, build_id, TMT_RULE_RETURN_VALUE, zero ? 4u : 3u, 0, zero ? "true" : "false",
                  zero ? "return true instead of false" : "return false instead of true", false);
      return;
    }
    if (zero && (s->op & 1u)) return;
    push_mutant(out, s, build_id, TMT_RULE_RETURN_VALUE, zero ? 2u : 1u, 0, zero ? "1" : "0",
                zero ? "return 1 instead of 0" : "return 0 instead of the value", false);
  } else if (s->rule == TMT_RULE_STMT_REMOVE) {
    push_mutant(out, s, build_id, TMT_RULE_STMT_REMOVE, 1u, 0, "(void)0", "remove the statement", false);
  } else if (s->rule == TMT_RULE_MACRO_SWAP) {
    if (!s->alt_text[0] || s->op_end_off <= s->op_start_off) return;
    replace_op_in_expr(s, s->alt_text, repl, sizeof(repl));
    snprintf(desc, sizeof(desc), "replace macro %.*s with %s",
             (int)(s->op_end_off - s->op_start_off), s->expr_text + (s->op_start_off - s->start_off),
             s->alt_text);
    push_mutant(out, s, build_id, TMT_RULE_MACRO_SWAP, s->op, 0, repl, desc, false);
  }
}

void tmt_expand_site_mutants(const tmt_site *s, uint64_t build_id, int profile,
                             bool source_only, bool source_margins, tmt_mutant_list *out) {
  bool probe = (s->probe_eligible != 0 && !source_only && profile != TMT_PROFILE_SOURCE_ONLY);
  char repl[256];
  char desc[256];

  if (s->rule == TMT_RULE_CMP_BOUNDARY || s->rule == TMT_RULE_CMP_NEGATION) {
    if (s->op >= TMT_OP_LT && s->op <= TMT_OP_GE && s->dom != TMT_DOM_PTR) {
      uint32_t flipped = TmtCTypes_flip_cmp_op(s->op);
      replace_op_in_expr(s, tmt_op_symbol(flipped), repl, sizeof(repl));
      snprintf(desc, sizeof(desc), "replace %s with %s", tmt_op_symbol(s->op), tmt_op_symbol(flipped));
      push_mutant(out, s, build_id, TMT_RULE_CMP_BOUNDARY, flipped, 0, repl, desc, probe);
    }
    uint32_t neg = TmtCTypes_negate_cmp_op(s->op);
    replace_op_in_expr(s, tmt_op_symbol(neg), repl, sizeof(repl));
    snprintf(desc, sizeof(desc), "replace %s with %s", tmt_op_symbol(s->op), tmt_op_symbol(neg));
    push_mutant(out, s, build_id, TMT_RULE_CMP_NEGATION, neg, 0, repl, desc, probe);

    /* Constant integer threshold K-1 / K+1 (checked in common type T before generating) */
    if (profile == TMT_PROFILE_LOGIC) {
      /* logic: no literal threshold or margin mutants */
    } else if (s->rhs_is_const && s->op >= TMT_OP_LT && s->op <= TMT_OP_GE &&
        s->dom >= TMT_DOM_I32 && s->dom <= TMT_DOM_U64) {
      bool can_dec = false, can_inc = false;
      uint64_t k_dec = 0, k_inc = 0;
      if (s->dom == TMT_DOM_I32) {
        int32_t k = (int32_t)(int64_t)s->rhs_const_u64;
        if (k > INT32_MIN) { can_dec = true; k_dec = (uint64_t)(int64_t)(int32_t)(k - 1); }
        if (k < INT32_MAX) { can_inc = true; k_inc = (uint64_t)(int64_t)(int32_t)(k + 1); }
      } else if (s->dom == TMT_DOM_U32) {
        uint32_t k = (uint32_t)s->rhs_const_u64;
        if (k > 0u) { can_dec = true; k_dec = (uint64_t)(k - 1u); }
        if (k < UINT32_MAX) { can_inc = true; k_inc = (uint64_t)(k + 1u); }
      } else if (s->dom == TMT_DOM_I64) {
        int64_t k = (int64_t)s->rhs_const_u64;
        if (k > INT64_MIN) { can_dec = true; k_dec = (uint64_t)(k - 1LL); }
        if (k < INT64_MAX) { can_inc = true; k_inc = (uint64_t)(k + 1LL); }
      } else if (s->dom == TMT_DOM_U64) {
        uint64_t k = s->rhs_const_u64;
        if (k > 0ULL) { can_dec = true; k_dec = k - 1ULL; }
        if (k < UINT64_MAX) { can_inc = true; k_inc = k + 1ULL; }
      }

      size_t lhs_len = (s->op_end_off >= s->start_off) ? (s->op_end_off - s->start_off) : 0;
      if (lhs_len > strlen(s->expr_text)) lhs_len = strlen(s->expr_text);
      if (can_dec) {
        char lit[64];
        tmt_format_literal(s->dom, k_dec, lit, sizeof(lit));
        snprintf(repl, sizeof(repl), "%.*s %s", (int)lhs_len, s->expr_text, lit);
        snprintf(desc, sizeof(desc), "decrement threshold to %s", lit);
        push_mutant(out, s, build_id, TMT_RULE_INT_THRESHOLD, s->op, k_dec, repl, desc, probe);
      }
      if (can_inc) {
        char lit[64];
        tmt_format_literal(s->dom, k_inc, lit, sizeof(lit));
        snprintf(repl, sizeof(repl), "%.*s %s", (int)lhs_len, s->expr_text, lit);
        snprintf(desc, sizeof(desc), "increment threshold to %s", lit);
        push_mutant(out, s, build_id, TMT_RULE_INT_THRESHOLD, s->op, k_inc, repl, desc, probe);
      }
    } else if (!s->rhs_is_const && s->op >= TMT_OP_LT && s->op <= TMT_OP_GE &&
               s->dom >= TMT_DOM_I32 && s->dom <= TMT_DOM_U64 &&
               (probe || (source_margins && !s->skip_reason[0]))) {
      /* Variable RHS margin: cast RHS to the exact common comparison type T so probe & source match */
      size_t lhs_len = (s->op_end_off >= s->start_off) ? (s->op_end_off - s->start_off) : 0;
      size_t roff = (s->rhs_start_off >= s->start_off) ? (s->rhs_start_off - s->start_off) : 0;
      size_t rlen = (s->rhs_end_off >= s->rhs_start_off) ? (s->rhs_end_off - s->rhs_start_off) : 0;
      size_t elen = strlen(s->expr_text);
      const char *cast_ty = (s->dom == TMT_DOM_I32) ? "int" :
                            (s->dom == TMT_DOM_U32) ? "unsigned int" :
                            (s->dom == TMT_DOM_I64) ? "long long" : "unsigned long long";
      const char *one_lit = (s->dom == TMT_DOM_I32) ? "1" :
                            (s->dom == TMT_DOM_U32) ? "1U" :
                            (s->dom == TMT_DOM_I64) ? "1LL" : "1ULL";
      if (lhs_len <= elen && roff + rlen <= elen && rlen > 0) {
        snprintf(repl, sizeof(repl), "%.*s ((%s)(%.*s) - %s)",
                 (int)lhs_len, s->expr_text, cast_ty, (int)rlen, s->expr_text + roff, one_lit);
        push_mutant(out, s, build_id, TMT_RULE_CMP_MARGIN, 1u, 0, repl, "variable RHS margin -1", probe);
        snprintf(repl, sizeof(repl), "%.*s ((%s)(%.*s) + %s)",
                 (int)lhs_len, s->expr_text, cast_ty, (int)rlen, s->expr_text + roff, one_lit);
        push_mutant(out, s, build_id, TMT_RULE_CMP_MARGIN, 2u, 0, repl, "variable RHS margin +1", probe);
      }
    }
  } else if (s->rule == TMT_RULE_LOGICAL_OP) {
    const char *flip = (s->op == 1u) ? "||" : "&&";
    replace_op_in_expr(s, flip, repl, sizeof(repl));
    /* Flipping an outer && leaves an inner && beside ||, rejected by -Werror=parentheses.
       Keep the spelling of simple flips, which is also part of the mutant ID. */
    if (s->op != 1u || strstr(repl, "&&")) {
      /* The outer || of a || b || c written as "a || b && c" would read a || (b && c): both
         operands are parenthesized, (a || b) && (c), as the probe evaluates them. Always: a || may
         hide in either as "or" (<iso646.h>) or in a macro (#define EITHER a || b), where nothing
         in the text shows it. "||" and "&&" have one length, so the operands stand where they did */
      size_t lo = s->lhs_start_off - s->start_off;
      size_t ll = (s->lhs_end_off > s->lhs_start_off) ? (size_t)(s->lhs_end_off - s->lhs_start_off) : 0;
      size_t ro = s->rhs_start_off - s->start_off;
      size_t rl_ = (s->rhs_end_off > s->rhs_start_off) ? (size_t)(s->rhs_end_off - s->rhs_start_off) : 0;
      size_t total = strlen(repl);
      if (s->lhs_start_off >= s->start_off && s->rhs_start_off >= s->lhs_end_off && ll > 0 && rl_ > 0 &&
          lo + ll <= ro && ro + rl_ <= total) {
        /* cut off when it does not fit: the source rewrite then refuses it */
        char wrapped[sizeof(repl) + 4];
        snprintf(wrapped, sizeof(wrapped), "%.*s(%.*s)%.*s(%.*s)%s", (int)lo, repl, (int)ll, repl + lo,
                 (int)(ro - lo - ll), repl + lo + ll, (int)rl_, repl + ro, repl + ro + rl_);
        snprintf(repl, sizeof(repl), "%.*s", (int)sizeof(repl) - 1, wrapped);
      }
    }
    /* Group the entire flip inside a longer chain. An inner || needs it for precedence,
       an inner && for -Wlogical-op-parentheses. A full record is refused at rewrite time. */
    char grouped[sizeof(repl) + 2];
    snprintf(grouped, sizeof(grouped), "(%s)", repl);
    snprintf(repl, sizeof(repl), "%.*s", (int)sizeof(repl) - 1, grouped);
    snprintf(desc, sizeof(desc), "replace %s with %s", s->op == 1u ? "&&" : "||", flip);
    push_mutant(out, s, build_id, TMT_RULE_LOGICAL_OP, 1u, 0, repl, desc, probe);

    /* Logical operand drop: source & probe both use (!!(lhs)) / (!!(rhs)) so values match */
    size_t llen = (s->lhs_end_off >= s->lhs_start_off && s->lhs_start_off >= s->start_off)
                  ? (s->lhs_end_off - s->lhs_start_off) : 0;
    size_t rlen = (s->rhs_end_off >= s->rhs_start_off && s->rhs_start_off >= s->start_off)
                  ? (s->rhs_end_off - s->rhs_start_off) : 0;
    size_t loff = s->lhs_start_off - s->start_off;
    size_t roff = s->rhs_start_off - s->start_off;
    size_t elen = strlen(s->expr_text);
    if (loff + llen <= elen && llen > 0) {
      snprintf(repl, sizeof(repl), "(!!(%.*s))", (int)llen, s->expr_text + loff);
      push_mutant(out, s, build_id, TMT_RULE_LOGICAL_OPERAND, 2u, 0, repl, "replace logical expr with !!(lhs)", probe);
    }
    if (roff + rlen <= elen && rlen > 0) {
      snprintf(repl, sizeof(repl), "(!!(%.*s))", (int)rlen, s->expr_text + roff);
      push_mutant(out, s, build_id, TMT_RULE_LOGICAL_OPERAND, 3u, 0, repl, "replace logical expr with !!(rhs)", probe);
    }
  } else if (s->rule == TMT_RULE_LOOP_CONTROL) {
    const char *flip = (s->op == 1u) ? "continue" : "break";
    push_mutant(out, s, build_id, TMT_RULE_LOOP_CONTROL, s->op, 0, flip,
                s->op == 1u ? "replace break with continue" : "replace continue with break", false);
  } else {
    expand_source_rule(s, build_id, out);
  }
}
