#define _POSIX_C_SOURCE 200809L
#define _XOPEN_SOURCE 700
#ifdef __APPLE__
#define _DARWIN_C_SOURCE
#endif

#include "tmt_internal.h"
#include "tmt_gate_policy.h"

#include <ctype.h>
#include <inttypes.h>
#include <limits.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

typedef struct span_node_s {
  const tmt_site *site;
  uint32_t assigned_id;
  int parent;
  int first_child;
  int next_sibling;
} span_node;

/* The operator a TMT_SRC_* code stands for */
static const char *src_op_text(uint32_t kind) {
  static const char *const names[] = { "", "+", "-", "*", "/", "%", "&", "|", "^", "<<", ">>" };
  return kind < sizeof(names) / sizeof(names[0]) ? names[kind] : "";
}

_Static_assert(TMT_ARITH_ADD == TMT_SRC_ADD && TMT_ARITH_SUB == TMT_SRC_SUB && TMT_ARITH_MUL == TMT_SRC_MUL &&
               TMT_ARITH_DIV == TMT_SRC_DIV && TMT_ARITH_REM == TMT_SRC_REM, "the codes the proved exchange is about");

/* The code of the operator that takes the place of an arithmetic site's, by its op (TMT_ARITH_NONE: no mutant) */
uint32_t tmt_site_arith_swap(uint32_t op) {
  return tmt_arith_swap(op & TMT_SRC_OP_MASK, (op & TMT_SRC_RHS_PTR) != 0, (op & TMT_SRC_FLOAT) != 0,
                        (op & TMT_SRC_RHS_ZERO) != 0, (op & TMT_SRC_RHS_UNIT) != 0);
}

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
  /* On one span: the guard around the condition, and that around the operator the condition is */
  return (int)tmt_same_span_depth(sa->site->rule) - (int)tmt_same_span_depth(sb->site->rule);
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

/* What stands between the letter and the slot in the names of a probe's temporaries (tmt_rt_l_7_): more "_" in a
   row than the source has anywhere, if it has names that begin as they do, and than such a name the scan met
   (seen: one a macro of a header or a continued line makes). An operand then never names one */
static char *g_name_gap;

static int set_name_gap(const char *src, size_t len, uint32_t seen) {
  size_t n = (size_t)seen + 1u;
  if (strstr(src, "tmt_rt_")) {
    const uint32_t written = tmt_longest_underscores((const uint8_t *)src, (uint32_t)len);
    if (written > seen) n = (size_t)written + 1u;
  }
  free(g_name_gap);
  g_name_gap = (char *)malloc(n + 1);
  if (!g_name_gap) return -1;
  memset(g_name_gap, '_', n);
  g_name_gap[n] = '\0';
  return 0;
}

static void render_probe_node(const char *src, const span_node *nodes, size_t n_nodes,
                              int idx, tmt_strbuf *out) {
  const tmt_site *s = nodes[idx].site;
  uint32_t sid = nodes[idx].assigned_id;
  /* No exchange (x + 0): only the probes in the operands, each written once. The scan gives such a site no probe */
  if (s->rule == TMT_RULE_ARITH_OP && tmt_site_arith_swap(s->op) == TMT_ARITH_NONE) {
    render_range_with_children(src, s->start_off, s->end_off, nodes, n_nodes, idx, out);
    return;
  }
  /* The probe starts with a name (tmt_rt_gate_...): after a letter, digit or _ it would merge with
     it ("return(a) < b" as "returntmt_rt_gate_u32(...)") */
  if (s->start_off > 0 && (isalnum((unsigned char)src[s->start_off - 1]) || src[s->start_off - 1] == '_')) {
    sb_append(out, " ", 1);
  }

  /* ! and conditions have one operand */
  bool one = s->rule == TMT_RULE_UNARY_OP || s->rule == TMT_RULE_COND_CONST || s->rule == TMT_RULE_GUARD_OUTCOME;
  uint32_t rhs_start = one ? s->end_off : s->rhs_start_off, rhs_end = one ? s->end_off : s->rhs_end_off;
  tmt_strbuf lhs, rhs, id; /* id ends the names of the temporaries: "_7_" */
  sb_init(&id);
  sb_appendf(&id, "%s%u_", g_name_gap, sid);
  sb_init(&lhs);
  sb_init(&rhs);
  append_line_breaks(src, s->start_off, s->lhs_start_off, &lhs);
  render_range_with_children(src, s->lhs_start_off, s->lhs_end_off, nodes, n_nodes, idx, &lhs);
  append_line_breaks(src, s->lhs_end_off, rhs_start, &lhs);
  render_range_with_children(src, rhs_start, rhs_end, nodes, n_nodes, idx, &rhs);
  append_line_breaks(src, rhs_end, s->end_off, &rhs);

  if (s->rule == TMT_RULE_CMP_BOUNDARY || s->rule == TMT_RULE_CMP_NEGATION) {
    /* The entry points return an int: != 0 is a bool in C++, as the comparison is */
    switch (s->dom) {
      case TMT_DOM_I32:
        sb_appendf(out, "(tmt_rt_gate_i32(%uu, (tmt_rt_i32)(%s), (tmt_rt_i32)(%s), %uu) != 0)", sid, lhs.data ? lhs.data : "", rhs.data ? rhs.data : "", s->op);
        break;
      case TMT_DOM_U32:
        sb_appendf(out, "(tmt_rt_gate_u32(%uu, (tmt_rt_u32)(%s), (tmt_rt_u32)(%s), %uu) != 0)", sid, lhs.data ? lhs.data : "", rhs.data ? rhs.data : "", s->op);
        break;
      case TMT_DOM_I64:
        sb_appendf(out, "(tmt_rt_gate_i64(%uu, (tmt_rt_i64)(%s), (tmt_rt_i64)(%s), %uu) != 0)", sid, lhs.data ? lhs.data : "", rhs.data ? rhs.data : "", s->op);
        break;
      case TMT_DOM_U64:
        sb_appendf(out, "(tmt_rt_gate_u64(%uu, (tmt_rt_u64)(%s), (tmt_rt_u64)(%s), %uu) != 0)", sid, lhs.data ? lhs.data : "", rhs.data ? rhs.data : "", s->op);
        break;
      case TMT_DOM_F64:
        sb_appendf(out, "(tmt_rt_gate_f64(%uu, (double)(%s), (double)(%s), %uu) != 0)", sid, lhs.data ? lhs.data : "", rhs.data ? rhs.data : "", s->op);
        break;
      case TMT_DOM_F32:
        /* Preserve IEEE binary32 rounding (e.g. float 16777216.0f == int 16777217) before widening */
        sb_appendf(out, "(tmt_rt_gate_f64(%uu, (double)(float)(%s), (double)(float)(%s), %uu) != 0)", sid, lhs.data ? lhs.data : "", rhs.data ? rhs.data : "", s->op);
        break;
      case TMT_DOM_PTR:
        /* a cast that drops no qualifier (-Wcast-qual); __extension__ for function pointers (-Wpedantic) */
        sb_appendf(out, "(tmt_rt_gate_ptr(%uu, __extension__ (const volatile void *)(%s), __extension__ (const volatile void *)(%s), %uu) != 0)", sid, lhs.data ? lhs.data : "", rhs.data ? rhs.data : "", s->op);
        break;
      default:
        sb_append(out, src + s->start_off, s->end_off - s->start_off);
        break;
    }
  } else if (s->rule == TMT_RULE_LOGICAL_OP) {
    /* The value is an int in C and a bool in C++, as that of the operator is: f(a && b) calls the same f.
       Preserve exact short-circuit evaluation, evaluation count, 0/1 value, and avoid identifier shadowing.
       Each operand is written once: in a && b && c the left operand holds the inner probe, and writing
       it once per mode made the instrumented source grow as 3^(terms-1).
       Modes: 0 the original operator, 1 the flipped one, 2 !!lhs, 3 !!rhs, 4 constant 1, else 0.
       The operator that decides on the left operand alone does so when lhs differs from its
       identity (&&: 0, ||: 1), and the value is then lhs.
       Every if body is braced: the line breaks of the operands land inside them, and an unbraced body
       followed by a statement on the next line is what -Wmisleading-indentation (-Werror) reports */
    sb_appendf(out,
      "(__extension__ ({ tmt_rt_u32 tmt_rt_m%1$s = tmt_rt_gate_logic_mode(%2$uu); int tmt_rt_v%1$s = 0; "
      "int tmt_rt_r%1$s = 1; "
      "if (tmt_rt_m%1$s <= 2u) { tmt_rt_v%1$s = (%3$s) ? 1 : 0; } "
      "if (tmt_rt_m%1$s >= 4u) { tmt_rt_r%1$s = 0; tmt_rt_v%1$s = tmt_rt_m%1$s == 4u; } "
      "else if (tmt_rt_m%1$s == 2u) { tmt_rt_r%1$s = 0; } "
      "else if (tmt_rt_m%1$s != 3u && tmt_rt_v%1$s != ((tmt_rt_m%1$s == 0u) == %4$d)) { tmt_rt_r%1$s = 0; } "
      "if (tmt_rt_r%1$s) { tmt_rt_v%1$s = (%5$s) ? 1 : 0; } "
      "tmt_rt_v%1$s != 0; }))",
      id.data, sid, lhs.data ? lhs.data : "", s->op == 1u ? 1 : 0, rhs.data ? rhs.data : "");
  } else if (one) {
    /* An int in C and a bool in C++, as !x is; the operand is evaluated once, before the site counts. A
       condition is written (x) ? 1 : 0, not !!(x), which would call a C++ class's operator! */
    bool drop = s->rule == TMT_RULE_UNARY_OP;
    sb_appendf(out, "(tmt_rt_gate_truth(%uu, %s(%s)%s) != 0)", sid, drop ? "!" : "", lhs.data ? lhs.data : "", drop ? "" : " ? 1 : 0");
  } else {
    /* An integer operator. Each operand is written and evaluated once, left before right. Unary plus promotes
       them (a bit-field has no type of its own to declare), and the result has the type the operands meet in. A
       change is noted before the exchanged operator runs, which may trap (x / 0) */
    uint32_t kind = s->op & TMT_SRC_OP_MASK;
    const char *was = src_op_text(kind), *now = src_op_text(tmt_site_arith_swap(s->op));
    sb_appendf(out,
      "(__extension__ ({ TMT_RT_AUTO tmt_rt_l%1$s = +(%3$s); TMT_RT_AUTO tmt_rt_q%1$s = +(%4$s); "
      "__typeof__(tmt_rt_l%1$s %5$s tmt_rt_q%1$s) tmt_rt_v%1$s; "
      "if (tmt_rt_gate_logic_mode(%2$uu) == 1u) { "
      "if (TMT_RT_INT_DIFFERS(%6$uu, __typeof__(tmt_rt_v%1$s), tmt_rt_l%1$s, tmt_rt_q%1$s)) { tmt_rt_mark_diverged(%2$uu); } "
      "tmt_rt_v%1$s = tmt_rt_l%1$s %7$s tmt_rt_q%1$s; } else { tmt_rt_v%1$s = tmt_rt_l%1$s %5$s tmt_rt_q%1$s; } tmt_rt_v%1$s; }))",
      id.data, sid, lhs.data ? lhs.data : "", rhs.data ? rhs.data : "", was, kind, now);
  }

  sb_free(&id);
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

/* The source as the compile command names it, for #line: __FILE__ then expands as in the plain build */
static char g_source_name[PATH_MAX];

/* Set (or with NULL clear) that name. tmt-cc knows the command line; without it line_name() derives
   the name from the working directory. */
void tmt_instrument_set_source_name(const char *path) {
  int n = snprintf(g_source_name, sizeof(g_source_name), "%s", path ? path : "");
  if (n < 0 || (size_t)n >= sizeof(g_source_name)) g_source_name[0] = '\0';
}

/* The name for #line of a source at rel under the project: as the command gave it when known, else
   relative to the working directory when it lies below it (cd src && cc -c a.c), else absolute (an
   out-of-source build names it so) */
static void line_name(const char *rel, char out[PATH_MAX]) {
  if (g_source_name[0]) {
    snprintf(out, PATH_MAX, "%s", g_source_name);
    return;
  }
  snprintf(out, PATH_MAX, "%s", rel);
  const char *env = getenv("TMT_PROJECT_ROOT");
  char root[PATH_MAX], cwd[PATH_MAX], path[PATH_MAX];
  if (!env || !env[0] || rel[0] == '/' || !realpath(env, root) || !getcwd(cwd, sizeof(cwd)) || strcmp(root, cwd) == 0) return;
  int n = snprintf(path, sizeof(path), "%s/%s", strcmp(root, "/") == 0 ? "" : root, rel);
  if (n < 0 || (size_t)n >= sizeof(path)) return;
  size_t len = strlen(cwd);
  bool below = strncmp(path, cwd, len) == 0 && path[len] == '/';
  snprintf(out, PATH_MAX, "%s", below ? path + len + 1 : path);
}

/*
 * Instrument eligible probe sites using AST bottom-up composition and
 * Pulse-verified TmtCPatch_apply_spans for top-level disjoint spans.
 */
int tmt_instrument_source(const char *src, size_t src_len,
                          const tmt_site_list *sites, uint32_t base_site_id,
                          uint64_t build_id, char **out_src, size_t *out_len) {
  if (set_name_gap(src, src_len, sites->name_run) != 0) return -1;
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
    char name[PATH_MAX];
    line_name(sites->items[0].file, name);
    sb_append_str(&final_src, "#line 1 \"");
    for (const char *c = name; *c; c++) {
      if (*c == '"' || *c == '\\') sb_append(&final_src, "\\", 1);
      sb_append(&final_src, c, 1);
    }
    sb_append_str(&final_src, "\"\n");
  } else {
    sb_append_str(&final_src, "#line 1\n");
  }
  /* A UTF-8 byte order mark is one at the start of a file only, and the source is not at it any more
     (no site starts before it: the text there is as it was) */
  size_t bom = written >= 3 && memcmp(patched, "\xef\xbb\xbf", 3) == 0 ? 3 : 0;
  sb_append(&final_src, (const char *)patched + bom, written - bom);
  free(patched);

  sb_appendf(&final_src,
    /* The marker tmt-cc looks for in a link's output (holds_instrumented_code in tmt_cc.c),
       kept by the constructor's read of it; written as two literals so that tmtc's own binary,
       which holds this text, does not carry it. The TU's first site id follows it, so a link's
       output tells which archive members it took */
    "\nstatic const char tmt_rt_tu_mark_%016" PRIx64 "[] = \"tmt-c-\" \"instrumented-tu:%08x\";\n"
    "__attribute__((constructor)) static void tmt_rt_tu_reg_%016" PRIx64 "(void) { "
    "(void)*(volatile const char *)tmt_rt_tu_mark_%016" PRIx64 "; "
    "tmt_rt_register_build((tmt_rt_u64)0x%08xu << 32 | 0x%08xu, %uu); }\n", /* no ULL: C89 has none */
    build_id, base_site_id, build_id, build_id, (uint32_t)(build_id >> 32), (uint32_t)build_id, (uint32_t)sites->count);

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

/* A replacement too long for its record names parts of the expression by their offsets in it,
   "r->first <marker 8:293> > 99", and is put together from the source when it is written.
   An expression that holds the marker itself is never recorded as it is (render_replacement). */
#define SLICE_OPEN "/*...expr["
#define SLICE_FMT SLICE_OPEN "%u:%u]...*/"

/* The replacement with its slices filled in from the expression's source text, or NULL when one does
   not lie in it (or out of memory). *sliced: it had any */
static char *fill_slices(const char *expr, size_t elen, const char *repl, bool *sliced) {
  tmt_strbuf sb;
  sb_init(&sb);
  *sliced = false;
  bool ok = sb_append_str(&sb, "") == 0;
  while (ok && *repl) {
    const char *at = strstr(repl, SLICE_OPEN);
    ok = sb_append(&sb, repl, at ? (size_t)(at - repl) : strlen(repl)) == 0;
    if (!at) break;
    unsigned a = 0, b = 0;
    int n = 0;
    ok = ok && sscanf(at, SLICE_FMT "%n", &a, &b, &n) == 2 && n > 0 && a <= b && b <= elen &&
         sb_append(&sb, expr + a, b - a) == 0;
    *sliced = true;
    repl = at + n;
  }
  if (ok && sb.data) return sb.data;
  sb_free(&sb);
  return NULL;
}

/* Whether text can be cut before t[at] without parting a token, a literal or a comment */
static bool token_boundary(const char *t, size_t n, size_t at) {
  if (at == 0 || at >= n) return true;
  for (size_t k = 0; k < at;) {
    size_t j = skip_literal(t, k, n);
    if (j == k && t[k] == '/' && k + 1 < n && t[k + 1] == '/') {
      while (j < n && t[j] != '\n') j++;
      if (at <= j) return false; /* also at its end: what follows would join the comment */
    }
    if (j == k) j += splice_len(t, k, n);
    if (j == k) j++;
    if (at < j) return false;
    k = j;
  }
  char a = t[at - 1], b = t[at];
#define TOKEN_CH(c) (isalnum((unsigned char)(c)) || (c) == '_' || (c) == '.' || (unsigned char)(c) >= 0x80)
#define PUNCT_CH(c) (strchr("+-*/%&|^<>=!:#?", (c)) != NULL)
  if (TOKEN_CH(a) && (TOKEN_CH(b) || b == '"' || b == '\'')) return false; /* L"x" is one token */
  if (PUNCT_CH(a) && PUNCT_CH(b)) return false;
  /* the sign of an exponent: 1e+5 */
  if (strchr("eEpP", a) && (b == '+' || b == '-')) return false;
  if ((a == '+' || a == '-') && at > 1 && strchr("eEpP", t[at - 2]) && TOKEN_CH(b)) return false;
#undef TOKEN_CH
#undef PUNCT_CH
  return true;
}

/* A replacement that fills its record may have been cut off there. (An expression cut off in its own
   record is read from the source.) */
bool tmt_mutant_texts_whole(const tmt_mutant *m) {
  return strnlen(m->replacement, sizeof(m->replacement)) < sizeof(m->replacement) - 1;
}

/* Declares a variable with the type of its value, in C and in C++ (GCC has no __auto_type there). A header can be
   compiled as both, so the text itself has to ask; clang takes __auto_type also before C++11. The lines after it keep
   their numbers */
#define SOURCE_AUTO "TMT_SOURCE_AUTO"
static const char source_auto_definition[] =
  "#if defined(__cplusplus) && !defined(__clang__)\n#define " SOURCE_AUTO " auto\n#else\n"
  "#define " SOURCE_AUTO " __auto_type\n#endif\n#line 1\n";

/* The text with that definition before it, behind a byte order mark, which only the start of a file may have.
   Frees text (NULL: no memory) */
static char *define_source_auto(char *text, size_t *len) {
  const size_t bom = *len >= 3 && memcmp(text, "\xef\xbb\xbf", 3) == 0 ? 3 : 0, head = sizeof(source_auto_definition) - 1;
  char *out = (char *)malloc(*len + head + 1);
  if (out) {
    memcpy(out, text, bom);
    memcpy(out + bom, source_auto_definition, head);
    memcpy(out + bom + head, text + bom, *len - bom);
    *len += head;
    out[*len] = '\0';
  }
  free(text);
  return out;
}

int tmt_apply_single_source_mutant(const char *src, size_t src_len,
                                   const tmt_mutant *m, char **out_src, size_t *out_len) {
  uint32_t starts[1] = { m->start_off };
  uint32_t ends[1] = { m->end_off };
  uint32_t roffs[1] = { 0 };
  uint32_t rlens[1] = { 0 };
  /* When the source span is the recorded expression (line breaks aside), write only the part
     where the replacement differs from it: line breaks and comments in the expression stay, so
     "x < // why\n 10" becomes "x <= // why\n 10", not a "10" inside the comment */
  size_t olen = strlen(m->original);
  /* What a cut-off replacement would write is not known, so the rewrite is refused */
  if (!tmt_mutant_texts_whole(m)) return -1;
  size_t span = m->end_off >= m->start_off && m->end_off <= src_len ? (size_t)(m->end_off - m->start_off) : 0;
  const char *orig = src + (span > 0 ? m->start_off : 0);
  /* A record that is full holds the beginning of a longer expression (a character of several bytes that
     did not fit is left out whole) */
  bool same = span > 0 && (span == olen || (span > olen && olen >= sizeof(m->original) - 4));
  for (size_t i = 0; same && i < olen; i++) same = flat_char(orig[i]) == flat_char(m->original[i]);
  /* A recorded text that is not the source's (the record drops what a terminal would misread, such
     as a bidirectional control in a string): a rewrite from it would change that text too */
  if (!same) return -1;
  bool sliced = false;
  char *filled = fill_slices(orig, span, m->replacement, &sliced);
  if (!filled) return -1;
  const char *repl = filled;
  {
    size_t rlen = strlen(repl);
    size_t pre = 0;
    while (pre < span && pre < rlen && flat_char(orig[pre]) == flat_char(repl[pre])) pre++;
    size_t post = 0;
    while (post < span - pre && post < rlen - pre && flat_char(orig[span - 1 - post]) == flat_char(repl[rlen - 1 - post])) {
      post++;
    }
    /* Line breaks go after the written part (below): not into a name its end shares with the
       expression's ("n1 +<line break>area(w, h1)" as "(n" + line break + "1)") */
    if (memchr(orig + pre, '\n', span - post - pre)) {
      while (post > 0 && !token_boundary(repl, rlen, rlen - post)) post--;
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
    /* (filled in from the source, it has the source's own line breaks, comments and splices) */
    if (flattened && !sliced) {
      size_t slen = 0;
      spliced = restore_splices(src, starts[0], ends[0], repl, rlens[0], &slen);
      if (!spliced) {
        free(filled);
        return -1;
      }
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
          free(filled);
          return -1;
        }
      }
      size_t wlen = rlens[0];
      if (!sliced) {
        with_breaks = block_line_comments(src, starts[0], ends[0], repl, rlens[0], lost, &wlen);
      } else if ((with_breaks = (char *)malloc(wlen + lost + 1)) != NULL) {
        memcpy(with_breaks, repl, wlen);
      }
      if (!with_breaks) {
        free(spliced);
        free(filled);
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
        free(filled);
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
    free(filled);
    free(spaced);
    return -1;
  }
  uint32_t written = TmtCPatch_apply_spans(
    (uint8_t *)src, (uint32_t)src_len,
    (uint8_t *)repl, rlens[0],
    1, starts, ends, roffs, rlens, dst, needed);
  free(with_breaks);
  free(spliced);
  free(filled);
  free(spaced);
  if (written == TmtCPatch_patch_invalid) {
    free(dst);
    return -1;
  }
  dst[written] = '\0';
  *out_src = (char *)dst;
  *out_len = written;
  if (m->rule == TMT_RULE_CMP_MARGIN && strstr(m->replacement, SOURCE_AUTO)) *out_src = define_source_auto(*out_src, out_len);
  return *out_src ? 0 : -1;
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
  memcpy(m.source_sha256, s->source_sha256, sizeof(m.source_sha256));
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
  char id_rule[96];
  snprintf(id_rule, sizeof(id_rule), "%s", tmt_rule_name(rule));
  if (strstr(m.replacement, SLICE_OPEN)) {
    /* The texts show a part of the expression only: what the mutant does goes into its id too (the
       ids of those written in full stay what they were) */
    snprintf(id_rule, sizeof(id_rule), "%s#%u:%" PRIx64, tmt_rule_name(rule), mut_op, param_u64);
  }
  tmt_compute_mutant_id(m.file, m.enclosing_fn, m.original, s->occurrence, id_rule, m.replacement, m.id);
  tmt_mutant_list_push(out, &m);
}

/* A piece of a replacement: a text, or (text NULL) the expression's bytes [a, b) */
typedef struct {
  const char *text;
  uint32_t a, b;
} repl_part;
#define LIT(t) { (t), 0, 0 }
#define SRC(from, to) { NULL, (from) - s->start_off, (to) - s->start_off }

/* Puts a replacement together. When it does not fit its record, or a part lies beyond what the site
   records of a long expression, the longer parts are named by their offsets (SLICE_FMT); whether it
   does is decided by offsets alone, so that a scan and the record read back agree on the id. */
static bool render_replacement(const tmt_site *s, const repl_part *parts, size_t n, char *out, size_t cap) {
  const char *expr = s->expr_text;
  uint32_t held = (uint32_t)strlen(expr), span = s->end_off - s->start_off;
  bool cut = span >= sizeof(s->expr_text);
  if (cut && held > sizeof(s->expr_text) - 4) held = sizeof(s->expr_text) - 4; /* its last character may be cut */
  bool named = cut || strstr(expr, SLICE_OPEN) != NULL;
  size_t total = 0;
  for (size_t i = 0; i < n; i++) {
    if (!parts[i].text && parts[i].a > parts[i].b) return false;
    total += parts[i].text ? strlen(parts[i].text) : parts[i].b - parts[i].a;
  }
  named = named || total >= cap - 1;
  size_t len = 0;
  bool headed = false;
  for (size_t i = 0; i < n; i++) {
    int w;
    if (parts[i].text) {
      w = snprintf(out + len, cap - len, "%s", parts[i].text);
    } else {
      uint32_t a = parts[i].a < held || named ? parts[i].a : held, b = parts[i].b < held || named ? parts[i].b : held;
      uint32_t shown = b;
      if (named) {
        /* Written out only where line breaks read as spaces change nothing: no comment, literal or
           splice. The first long part shows how it begins */
        uint32_t most = b - a <= 24 ? b : headed ? a : a + 32;
        shown = a;
        while (shown < most && shown < held && !strchr("/\\\"'", expr[shown])) shown++;
        while (shown < b && shown > a && ((unsigned char)expr[shown] & 0xc0) == 0x80) shown--;
        if (b - a <= 24 && shown < b) shown = a;
        headed = headed || b - a > 24;
      }
      w = shown == b ? snprintf(out + len, cap - len, "%.*s", (int)(b - a), expr + (a < held ? a : held))
                     : snprintf(out + len, cap - len, "%.*s" SLICE_FMT, (int)(shown - a), expr + (a < held ? a : held), shown, b);
    }
    if (w < 0 || (size_t)w >= cap - len) return false;
    len += (size_t)w;
  }
  return len > 0 && len < cap - 1;
}

/* The expression with new_op for its operator */
static bool replace_op_in_expr(const tmt_site *s, const char *new_op, char *out, size_t cap) {
  if (s->op_start_off < s->start_off || s->op_end_off < s->op_start_off || s->op_end_off > s->end_off) {
    snprintf(out, cap, "%s", new_op);
    return true;
  }
  const repl_part parts[] = { SRC(s->start_off, s->op_start_off), LIT(new_op), SRC(s->op_end_off, s->end_off) };
  return render_replacement(s, parts, 3, out, cap);
}

/* before, the expression's part [a, b), after */
static bool wrap_part(const tmt_site *s, const char *before, uint32_t a, uint32_t b, const char *after, char *out, size_t cap) {
  if (a < s->start_off || b <= a || b > s->end_off) return false;
  const repl_part parts[] = { LIT(before), SRC(a, b), LIT(after) };
  return render_replacement(s, parts, 3, out, cap);
}

int tmt_margin_source_form(const tmt_mutant *m, char *out, size_t cap) {
  if (m->rule != TMT_RULE_CMP_MARGIN || m->dom < TMT_DOM_I32 || m->dom > TMT_DOM_U64 ||
      m->orig_op < TMT_OP_LT || m->orig_op > TMT_OP_GE || (m->mut_op_or_mode != 1u && m->mut_op_or_mode != 2u)) {
    return -1;
  }
  if (!tmt_mutant_texts_whole(m) || strstr(m->replacement, SLICE_OPEN)) return -1;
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
       Every variable has a value from the start, as constexpr functions need before C++20.
       Unary plus promotes bit-fields, which have no type to capture directly. */
    if (strstr(orig, "__tm_")) return -1;
    int n = snprintf(out, cap,
                     "__extension__ ({ " SOURCE_AUTO " __tm_l=+(%.*s); " SOURCE_AUTO " __tm_r=+(%.*s); "
                     "__typeof__(__tm_l+__tm_r) __tm_b=__tm_r,__tm_v=0; __tm_l %s "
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

/* The operator swapped where it is written, with a blank on a side where it touches another
   character (a+-b as a - -b, not a--b): for operators of the same precedence and associativity,
   whose operands then group as before; comments, line breaks and columns stay */
static bool swap_op_in_place(const tmt_site *s, const char *op, char *out, size_t cap) {
  size_t olen = strlen(s->expr_text), span = s->end_off - s->start_off;
  if (s->op_start_off < s->start_off || s->op_end_off <= s->op_start_off || s->op_end_off > s->end_off) return false;
  size_t pre = s->op_start_off - s->start_off, post = s->op_end_off - s->start_off;
  /* beyond the record of a long expression: a blank does no harm */
  bool lpad = pre > 0 && (pre > olen || !isspace((unsigned char)s->expr_text[pre - 1]));
  bool rpad = post < span && (post >= olen || !isspace((unsigned char)s->expr_text[post]));
  const repl_part parts[] = { SRC(s->start_off, s->op_start_off), LIT(lpad ? " " : ""), LIT(op), LIT(rpad ? " " : ""),
                              SRC(s->op_end_off, s->end_off) };
  return render_replacement(s, parts, 5, out, cap);
}

/* "((L) op (R))": the operands as they are written, grouped as the original groups them */
static bool binary_form(const tmt_site *s, const char *op, char *out, size_t cap) {
  if (s->lhs_start_off < s->start_off || s->lhs_end_off <= s->lhs_start_off || s->rhs_start_off < s->lhs_end_off ||
      s->rhs_end_off <= s->rhs_start_off || s->rhs_end_off > s->end_off) return false;
  const repl_part parts[] = { LIT("(("), SRC(s->lhs_start_off, s->lhs_end_off), LIT(") "), LIT(op), LIT(" ("),
                              SRC(s->rhs_start_off, s->rhs_end_off), LIT("))") };
  return render_replacement(s, parts, 7, out, cap);
}

/* The rules beside comparisons, && and ||. `probe` tells whether the site has one: it switches the exchange
   of an arithmetic operator, ! dropped, a plain condition negated and a guard passed; the other mutants of
   the site, and every one without a probe, are judged by rebuilding the source */
static void expand_source_rule(const tmt_site *s, uint64_t build_id, bool narrow, bool probe, tmt_mutant_list *out) {
  char repl[256], desc[128];
  uint32_t kind = s->op & TMT_SRC_OP_MASK;
  bool fl = (s->op & TMT_SRC_FLOAT) != 0;
  if (s->rule == TMT_RULE_ARITH_OP) {
    /* + and - swap (a pointer on the right of + or of -, or two pointers, cannot), * and / swap,
       % becomes *; + and - also lose the right operand (len + 1 -> len). tmt_arith_swap leaves out the
       exchange in x + 0, x * 1 and the like; x in place of x + 0 may still differ, by its type */
    const char *to = src_op_text(tmt_site_arith_swap(s->op)), *from = src_op_text(kind);
    if (to[0] && swap_op_in_place(s, to, repl, sizeof(repl))) {
      snprintf(desc, sizeof(desc), "replace %s with %s", from, to);
      push_mutant(out, s, build_id, TMT_RULE_ARITH_OP, 1u, 0, repl, desc, probe);
    }
    if (!narrow && (kind == TMT_SRC_ADD || kind == TMT_SRC_SUB) && !(s->op & TMT_SRC_RHS_PTR) &&
        wrap_part(s, "(", s->lhs_start_off, s->lhs_end_off, ")", repl, sizeof(repl))) {
      snprintf(desc, sizeof(desc), "drop the right operand of %s", from);
      push_mutant(out, s, build_id, TMT_RULE_ARITH_OP, 2u, 0, repl, desc, false);
    }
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
    /* Keep the truth conversion and the C++ bool result without invoking another operator. */
    bool overloads = (s->op & TMT_SRC_OVERLOADS) != 0;
    const char *open = overloads ? "((" : kind == 3u ? "(!!(" : "(";
    const char *close = overloads ? ") ? true : false)" : kind == 3u ? "))" : ")";
    if (!wrap_part(s, open, s->lhs_start_off, s->lhs_end_off, close, repl, sizeof(repl))) return;
    snprintf(desc, sizeof(desc), "drop unary %s", kind == 1u ? "-" : kind == 2u ? "~" : "!");
    push_mutant(out, s, build_id, TMT_RULE_UNARY_OP, kind, 0, repl, desc, probe);
  } else if (s->rule == TMT_RULE_MEMCPY_LENGTH) {
    if (strstr(s->expr_text, "__tmt_copy_len")) return;
    if (!wrap_part(s, "(__extension__ ({ __typeof__(sizeof(0)) __tmt_copy_len = (", s->start_off, s->end_off,
                   "); __tmt_copy_len - (__tmt_copy_len != 0); }))", repl, sizeof(repl))) return;
    push_mutant(out, s, build_id, TMT_RULE_MEMCPY_LENGTH, s->op, 0, repl,
                "shorten a nonzero memcpy length by one byte", false);
  } else if (s->rule == TMT_RULE_INC_DEC) {
    if (!replace_op_in_expr(s, s->op == 1u ? "--" : "++", repl, sizeof(repl))) return;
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
    if (!replace_op_in_expr(s, to, repl, sizeof(repl))) return;
    snprintf(desc, sizeof(desc), "replace %s= with %s", src_op_text(kind), to);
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
    if (kind != 1u && !narrow) {
      push_mutant(out, s, build_id, TMT_RULE_COND_CONST, 1u, 0, "1", "replace the condition with 1 (always true)", false);
    }
    if (kind != 2u && !narrow) {
      push_mutant(out, s, build_id, TMT_RULE_COND_CONST, 2u, 0, "0", "replace the condition with 0 (always false)", false);
    }
    bool overloads = (s->op & TMT_SRC_OVERLOADS) != 0; /* !(x) could call a class's operator! */
    if (wrap_part(s, overloads ? "((" : "!(", s->start_off, s->end_off, overloads ? ") ? false : true)" : ")", repl, sizeof(repl))) {
      push_mutant(out, s, build_id, TMT_RULE_COND_NEGATE, 1u, 0, repl, "negate the condition", probe);
    }
  } else if (s->rule == TMT_RULE_GUARD_OUTCOME) {
    bool overloads = (s->op & TMT_SRC_OVERLOADS) != 0; /* (x) && 0 could call a class's operator&& */
    if (!wrap_part(s, overloads ? "(((" : "((", s->start_off, s->end_off, overloads ? ") ? true : false) && false)" : ") && 0)",
                   repl, sizeof(repl))) return;
    push_mutant(out, s, build_id, TMT_RULE_GUARD_OUTCOME, TMT_TRUTH_SKIP, 0, repl, "go on where the guard leaves", probe);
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
    if (!replace_op_in_expr(s, s->alt_text, repl, sizeof(repl))) return;
    snprintf(desc, sizeof(desc), "replace macro %.*s with %s",
             (int)(s->op_end_off - s->op_start_off), s->expr_text + (s->op_start_off - s->start_off),
             s->alt_text);
    push_mutant(out, s, build_id, TMT_RULE_MACRO_SWAP, s->op, 0, repl, desc, false);
  }
}

void tmt_expand_site_mutants(const tmt_site *s, uint64_t build_id, int profile,
                             bool source_only, bool source_margins, tmt_mutant_list *out) {
  bool probe = (s->probe_eligible != 0 && !source_only && profile != TMT_PROFILE_SOURCE_ONLY);
  /* Without a probe where the compiler decides the comparison, or because tmt-cc took it away (no slot left, refused
     by the compiler): its margins stay, judged by rebuilding. Under --source-only they are made on request */
  const bool held_back = strcmp(s->skip_reason, "const-expr") == 0 || strcmp(s->skip_reason, "probe-slots") == 0 ||
                         strcmp(s->skip_reason, "probe-not-compiled") == 0;
  const bool unprobed = !s->probe_eligible && held_back && (!source_only || source_margins);
  char repl[256];
  char desc[256];

  if (s->rule == TMT_RULE_CMP_BOUNDARY || s->rule == TMT_RULE_CMP_NEGATION) {
    if (s->op >= TMT_OP_LT && s->op <= TMT_OP_GE && s->dom != TMT_DOM_PTR) {
      uint32_t flipped = TmtCTypes_flip_cmp_op(s->op);
      snprintf(desc, sizeof(desc), "replace %s with %s", tmt_op_symbol(s->op), tmt_op_symbol(flipped));
      if (replace_op_in_expr(s, tmt_op_symbol(flipped), repl, sizeof(repl)))
        push_mutant(out, s, build_id, TMT_RULE_CMP_BOUNDARY, flipped, 0, repl, desc, probe);
    }
    uint32_t neg = TmtCTypes_negate_cmp_op(s->op);
    snprintf(desc, sizeof(desc), "replace %s with %s", tmt_op_symbol(s->op), tmt_op_symbol(neg));
    if (replace_op_in_expr(s, tmt_op_symbol(neg), repl, sizeof(repl)))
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

      for (int inc = 0; inc < 2; inc++) {
        if (!(inc ? can_inc : can_dec)) continue;
        char lit[65] = " ";
        tmt_format_literal(s->dom, inc ? k_inc : k_dec, lit + 1, sizeof(lit) - 1);
        snprintf(desc, sizeof(desc), "%s threshold to %s", inc ? "increment" : "decrement", lit + 1);
        if (wrap_part(s, "", s->start_off, s->op_end_off, lit, repl, sizeof(repl)))
          push_mutant(out, s, build_id, TMT_RULE_INT_THRESHOLD, s->op, inc ? k_inc : k_dec, repl, desc, probe);
      }
    } else if (!s->rhs_is_const && s->op >= TMT_OP_LT && s->op <= TMT_OP_GE &&
               s->dom >= TMT_DOM_I32 && s->dom <= TMT_DOM_U64 &&
               (probe || unprobed || (source_margins && !s->skip_reason[0]))) {
      /* Variable RHS margin: cast RHS to the exact common comparison type T so probe & source match */
      const char *cast_ty = (s->dom == TMT_DOM_I32) ? "int" :
                            (s->dom == TMT_DOM_U32) ? "unsigned int" :
                            (s->dom == TMT_DOM_I64) ? "long long" : "unsigned long long";
      const char *one_lit = (s->dom == TMT_DOM_I32) ? "1" :
                            (s->dom == TMT_DOM_U32) ? "1U" :
                            (s->dom == TMT_DOM_I64) ? "1LL" : "1ULL";
      /* a long one has no overflow-free source form (tmt_margin_source_form): probes only, and where the probe was
         taken away the campaign says so */
      bool held = s->end_off - s->start_off < sizeof(s->expr_text);
      if ((held || probe || unprobed) && s->op_end_off > s->start_off && s->rhs_start_off >= s->op_end_off &&
          s->rhs_end_off > s->rhs_start_off && s->rhs_end_off <= s->end_off) {
        char open[32], close[2][16];
        snprintf(open, sizeof(open), " ((%s)(", cast_ty);
        snprintf(close[0], sizeof(close[0]), ") - %s)", one_lit);
        snprintf(close[1], sizeof(close[1]), ") + %s)", one_lit);
        for (uint32_t inc = 0; inc < 2; inc++) {
          const repl_part parts[] = { SRC(s->start_off, s->op_end_off), LIT(open), SRC(s->rhs_start_off, s->rhs_end_off),
                                      LIT(close[inc]) };
          if (render_replacement(s, parts, 4, repl, sizeof(repl)))
            push_mutant(out, s, build_id, TMT_RULE_CMP_MARGIN, inc + 1u, 0, repl,
                        inc ? "variable RHS margin +1" : "variable RHS margin -1", probe);
        }
      }
    }
  } else if (s->rule == TMT_RULE_LOGICAL_OP) {
    uint32_t kind = s->op & TMT_SRC_OP_MASK;
    /* C++: && and || written on these operands, or !, could call a function of the program. ?: asks each for its
       truth as the source does */
    bool overloads = (s->op & TMT_SRC_OVERLOADS) != 0;
    const char *flip = (kind == 1u) ? "||" : "&&";
    snprintf(desc, sizeof(desc), "replace %s with %s", kind == 1u ? "&&" : "||", flip);
    /* Flipping an outer && leaves an inner && beside ||, rejected by -Werror=parentheses.
       Keep the spelling of simple flips, which is also part of the mutant ID. */
    size_t elen = strlen(s->expr_text), pre = s->op_start_off - s->start_off, post = s->op_end_off - s->start_off;
    const char *inner = strstr(s->expr_text, "&&");
    while (inner && (size_t)(inner - s->expr_text) < post && (size_t)(inner - s->expr_text) + 2 > pre) {
      inner = strstr(inner + 1, "&&"); /* the operator itself */
    }
    bool wrap = kind != 1u || overloads || inner || elen < s->end_off - s->start_off;
    bool operands = s->lhs_start_off >= s->start_off && s->lhs_end_off > s->lhs_start_off &&
                    s->op_start_off >= s->lhs_end_off && s->rhs_start_off >= s->op_end_off &&
                    s->rhs_end_off > s->rhs_start_off && s->rhs_end_off <= s->end_off;
    bool made;
    const char *open = overloads ? "((" : "(", *close = overloads ? ") ? true : false)" : ")";
    if (wrap && operands) {
      /* The outer || of a || b || c written as "a || b && c" would read a || (b && c): both
         operands are parenthesized, (a || b) && (c), as the probe evaluates them. Always: a || may
         hide in either as "or" (<iso646.h>) or in a macro (#define EITHER a || b), where nothing
         in the text shows it.
         Group the entire flip inside a longer chain: an inner || needs it for precedence,
         an inner && for -Wlogical-op-parentheses. */
      const repl_part parts[] = { LIT("("), SRC(s->start_off, s->lhs_start_off), LIT(open), SRC(s->lhs_start_off, s->lhs_end_off),
                                  LIT(close), SRC(s->lhs_end_off, s->op_start_off), LIT(flip),
                                  SRC(s->op_end_off, s->rhs_start_off), LIT(open), SRC(s->rhs_start_off, s->rhs_end_off),
                                  LIT(close), SRC(s->rhs_end_off, s->end_off), LIT(")") };
      made = render_replacement(s, parts, sizeof(parts) / sizeof(parts[0]), repl, sizeof(repl));
    } else {
      const repl_part parts[] = { LIT("("), SRC(s->start_off, s->op_start_off), LIT(flip), SRC(s->op_end_off, s->end_off), LIT(")") };
      made = render_replacement(s, parts, sizeof(parts) / sizeof(parts[0]), repl, sizeof(repl));
    }
    if (made) push_mutant(out, s, build_id, TMT_RULE_LOGICAL_OP, 1u, 0, repl, desc, probe);

    /* Keep the truth value of one operand */
    const char *truth = overloads ? "((" : "(!!(", *end = overloads ? ") ? true : false)" : "))";
    if (wrap_part(s, truth, s->lhs_start_off, s->lhs_end_off, end, repl, sizeof(repl))) {
      push_mutant(out, s, build_id, TMT_RULE_LOGICAL_OPERAND, 2u, 0, repl, "replace logical expr with !!(lhs)", probe);
    }
    if (wrap_part(s, truth, s->rhs_start_off, s->rhs_end_off, end, repl, sizeof(repl))) {
      push_mutant(out, s, build_id, TMT_RULE_LOGICAL_OPERAND, 3u, 0, repl, "replace logical expr with !!(rhs)", probe);
    }
  } else if (s->rule == TMT_RULE_LOOP_CONTROL) {
    const char *flip = (s->op == 1u) ? "continue" : "break";
    push_mutant(out, s, build_id, TMT_RULE_LOOP_CONTROL, s->op, 0, flip,
                s->op == 1u ? "replace break with continue" : "replace continue with break", false);
  } else {
    expand_source_rule(s, build_id, profile == TMT_PROFILE_TARGETED || profile == TMT_PROFILE_LOGIC, probe, out);
  }
}
